#include "register_order.hpp"
#include "mir_sites.hpp"
#include "symbol_display.hpp"
#include "inferred_errors.hpp"
#include "lang/file_runtime.h"
#include "lang/mir.hpp"
#include "list_ownership.hpp"
#include <map>
#include "lang/numeric.hpp"
#include "lang/utf8.hpp"
#include <llvm/ADT/SmallString.h>
#include <algorithm>
#include <bit>
#include <numeric>
#include <ranges>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace lang {

Diagnostic::Diagnostic(std::string code, std::string message, Span span,
                       std::vector<RelatedSpan> related)
    : std::runtime_error(std::move(message)), code(std::move(code)), span(std::move(span)),
      related(std::move(related)) {}

namespace {
// Canonical signed APInt values can be ordered without widening a copy.
int signed_order(const llvm::APInt& a,const llvm::APInt& b) {
    if (a.isNegative()!=b.isNegative()) return a.isNegative()?-1:1;
    if (a.getBitWidth()!=b.getBitWidth())
        return (a.getBitWidth()<b.getBitWidth())!=a.isNegative()?-1:1;
    return a==b?0:a.slt(b)?-1:1;
}
bool canonical_bound(const llvm::APInt& bound) {
    return bound.getBitWidth() && bound.getBitWidth()<=maximum_bigint_bits &&
        bound.getSignificantBits()==bound.getBitWidth();
}
bool valid_node(const Type& t) {
    if (t.elements.size()>UINT32_MAX || t.type_arguments.size()>UINT32_MAX) return false;
    if (!t.is_array() && t.extent) return false;
    if (t.is_callable()) {
        if (t.bits || t.overflow!=OverflowPolicy::Checked || t.elements.empty() ||
            !t.fields.empty() || !t.nominal.empty() || !t.mutable_fields.empty() || !t.variant_fields.empty() ||
            !t.type_arguments.empty() || t.range || !t.invariants.empty() || (t.callable_effects&~effect_all)) return false;
        if (!t.callable_modes.empty() && (t.callable_modes.size()!=t.parameter_count() ||
            std::all_of(t.callable_modes.begin(),t.callable_modes.end(),[](auto mode){return mode==ParameterMode::Value;}))) return false;
        for (std::size_t i=0;i<t.parameter_count();++i) {
            switch (t.parameter_mode(i)) {
            case ParameterMode::Value: case ParameterMode::Borrow: case ParameterMode::Take: break;
            case ParameterMode::Inout: if (!(t.callable_effects&effect_mutate)) return false;break;
            case ParameterMode::Share: if (!t.elements[i].is_shared()) return false;break;
            default:return false;
            }
        }
        return true;
    }
    if (!t.callable_modes.empty() || t.callable_effects) return false;
    if (!t.invariants.empty()) {
        if (t.kind!=TypeKind::Struct) return false;
        const auto size=Type::natural(64);
        auto operand=[&](std::uint32_t index,FieldMeasure measure)->const Type* {
            if (index>=t.elements.size()) return nullptr;
            const auto& field=t.elements[index];
            switch (measure) {
            case FieldMeasure::Value: return &field;
            case FieldMeasure::ByteLength: return field.is_blob()?&size:nullptr;
            case FieldMeasure::ScalarLength: return field.is_text()?&size:nullptr;
            }
            return nullptr;
        };
        for (const auto& atom:t.invariants) {
            const auto* lhs=operand(atom.left,atom.left_measure);
            if (!lhs || (!atom.right && atom.right_measure!=FieldMeasure::Value)) return false;
            const auto& left=*lhs;
            if (atom.checks_emptiness()) {
                if (!left.is_blob() || atom.right || atom.constant) return false;
                continue;
            }
            if (atom.right.has_value()==atom.constant.has_value()) return false;
            if (!left.is_integer() && left!=Type::boolean()) return false;
            if (atom.right) {
                const auto* rhs=operand(*atom.right,atom.right_measure);
                if (!rhs || *rhs!=left) return false;
            }
            if (atom.constant) {
                if (left.is_big_integer()) {
                    if (!atom.constant->getBitWidth() || atom.constant->getBitWidth()>maximum_bigint_bits ||
                        atom.constant->getSignificantBits()!=atom.constant->getBitWidth()) return false;
                } else if (atom.constant->getBitWidth()!=left.bits) return false;
            }
            switch (atom.relation) {
            case Relation::Equal: case Relation::NotEqual: break;
            case Relation::Less: case Relation::LessEqual: case Relation::Greater: case Relation::GreaterEqual:
                if (!left.is_integer()) return false;
                break;
            default:return false;
            }
        }
    }
    if (!t.type_arguments.empty()) {
        if (t.kind!=TypeKind::Struct && !t.is_sum() && !t.is_distinct()) return false;
    }
    if (t.is_distinct()) {
        if (t.is_reader() && t!=Type::reader(false) && t!=Type::reader(true)) return false;
        if (t.bits || t.overflow!=OverflowPolicy::Checked || t.nominal.empty() || t.elements.size()!=1 ||
            !t.fields.empty() || !t.mutable_fields.empty() || !t.variant_fields.empty()) return false;
        if (t.range) {
            const auto& base=t.elements[0];
            const auto& r=*t.range;
            if (base.is_big_integer()) {
                if ((!r.low && !r.high) || (r.low && !canonical_bound(*r.low)) ||
                    (r.high && !canonical_bound(*r.high)) ||
                    (r.low && r.high && signed_order(*r.low,*r.high)>0)) return false;
            } else if (!base.is_fixed_integer() || !r.low || !r.high ||
                r.low->getBitWidth()!=base.bits || r.high->getBitWidth()!=base.bits ||
                (base.is_signed()?r.low->sgt(*r.high):r.low->ugt(*r.high))) return false;
        }
        return true;
    }
    if (t.range) return false;
    if (t.is_sum()) {
        if (t.bits || t.overflow!=OverflowPolicy::Checked || t.nominal.empty() || t.elements.empty()
            || t.fields.size()!=t.elements.size() || t.variant_fields.size()!=t.elements.size() || !t.mutable_fields.empty()) return false;
        std::unordered_set<std::string_view> variants;
        for (std::size_t i=0;i<t.elements.size();++i) {
            if (t.fields[i].empty() || !variants.insert(t.fields[i]).second) return false;
            const auto& payload=t.elements[i];
            const auto& fields=t.variant_fields[i];
            if (fields.empty()?payload!=Type::unit():(!payload.is_tuple() || payload.elements.size()!=fields.size())) return false;
            std::unordered_set<std::string_view> seen;
            for (const auto& field:fields) if (field.empty() || !seen.insert(field).second) return false;
        }
        if (inferred_errors(t)) {
            if (t.elements.size()<2 || t.elements.size()!=t.type_arguments.size()) return false;
            for (std::size_t i=0;i<t.elements.size();++i) {
                const auto& cause=t.type_arguments[i];
                if (inferred_errors(cause) || t.fields[i]!=cause.str() || t.elements[i].elements.size()!=1 ||
                    t.elements[i].elements.front()!=cause || t.variant_fields[i][0]!="cause") return false;
                if (i && (cause==Type::console_error() ||
                    (t.type_arguments[i-1]!=Type::console_error() && t.fields[i-1]>=t.fields[i]))) return false;
            }
        }
        if (t.nominal=="Result" && !t.is_result()) return false;
        if (t.nominal=="Option" && (t.type_arguments.size()!=1 || t.fields.size()!=2 || t.fields[0]!="None" || t.fields[1]!="Some"
            || !t.variant_fields[0].empty() || t.variant_fields[1].size()!=1 || t.variant_fields[1][0]!="value"
            || t.elements[1].elements[0]!=t.type_arguments[0])) return false;
        return true;
    }
    if (!t.variant_fields.empty()) return false;
    if (t.is_collection() || t.is_shared()) {
        if (t.bits || t.overflow!=OverflowPolicy::Checked || t.elements.size()!=1 ||
            !t.fields.empty() || !t.nominal.empty() || !t.mutable_fields.empty()) return false;
        // A fixed array has one element schema, independent of its length.
        if (t.is_shared() && t.elements[0].contains_result()) return false;
        return true;
    }
    if (t.is_product()) {
        if (t.bits || t.overflow!=OverflowPolicy::Checked) return false;
        if (t.is_tuple()) {
            if (t.elements.empty() || !t.fields.empty() || !t.nominal.empty() || !t.mutable_fields.empty()) return false;
        } else {
            if (t.fields.size()!=t.elements.size()) return false;
            if (t.kind==TypeKind::Record) {
                if (t.elements.empty() || !t.nominal.empty() || !t.mutable_fields.empty()) return false;
                for (std::size_t i=0;i<t.fields.size();++i)
                    if (t.fields[i].empty() || (i && t.fields[i-1]>=t.fields[i])) return false;
            } else {
                if (t.nominal.empty() || t.mutable_fields.size()!=t.fields.size()) return false;
                std::unordered_set<std::string_view> seen;
                for (const auto& name:t.fields) if (name.empty() || !seen.insert(name).second) return false;
            }
        }
        return true;
    }
    if (!t.elements.empty() || !t.fields.empty() || !t.nominal.empty() || !t.mutable_fields.empty()) return false;
    if (t.kind==TypeKind::Unit || t.kind==TypeKind::BigInt || t.is_blob()) return t.bits==0 && t.overflow==OverflowPolicy::Checked;
    if (t.kind==TypeKind::Bool) return t.bits==1 && t.overflow==OverflowPolicy::Checked;
    if (t.is_float()) return (t.bits==32 || t.bits==64) && t.overflow==OverflowPolicy::Checked;
    if (t.is_char()) return t.bits==21 && t.overflow==OverflowPolicy::Checked;
    return t.is_fixed_integer() && t.bits>0 && (t.overflow==OverflowPolicy::Checked
        || t.overflow==OverflowPolicy::Wrapping || t.overflow==OverflowPolicy::Saturating);
}
}
Type Type::record(std::vector<std::string> fields,std::vector<Type> elements) {
    if (fields.size()!=elements.size()) throw Diagnostic("E_TYPE","record field/type count mismatch");
    std::vector<std::size_t> order(fields.size());
    std::iota(order.begin(),order.end(),0);
    std::sort(order.begin(),order.end(),[&](auto a,auto b){return fields[a]<fields[b];});
    Type result{TypeKind::Record};
    for (auto i:order) {
        result.fields.push_back(std::move(fields[i]));
        result.elements.push_back(std::move(elements[i]));
    }
    return result;
}
Type Type::structure(std::string name,std::vector<std::string> fields,std::vector<Type> elements,std::vector<bool> mutable_fields) {
    if (mutable_fields.empty()) mutable_fields.resize(fields.size(),false);
    return {TypeKind::Struct,0,OverflowPolicy::Checked,std::move(elements),std::move(fields),std::move(name),std::move(mutable_fields)};
}
Type Type::sum(std::string name,std::vector<std::string> variants,std::vector<std::vector<std::string>> fields,
               std::vector<std::vector<Type>> payloads) {
    std::vector<Type> elements;
    for (auto& payload:payloads) elements.push_back(payload.empty()?unit():tuple(std::move(payload)));
    return {TypeKind::Enum,0,OverflowPolicy::Checked,std::move(elements),std::move(variants),std::move(name),{},std::move(fields)};
}
Type Type::conversion_error() {
    return sum("ConversionError",{"OutOfRange","ConstraintViolation"},{{},{}},{{},{}});
}
Type Type::result(Type success,Type error) {
    auto shape=sum("Result",{"Ok","Err"},{{"value"},{"error"}},{{success},{error}});
    shape.type_arguments={std::move(success),std::move(error)};
    return shape;
}
Type Type::conversion_result(Type target) {
    return result(std::move(target),conversion_error());
}
Type Type::option(Type payload) {
    auto shape=sum("Option",{"None","Some"},{{},{"value"}},{{},{payload}});
    shape.type_arguments={std::move(payload)};
    return shape;
}
Type Type::sequence_error() { return sum("SequenceError",{"OutOfBounds","ZeroStep"},{{},{}},{{},{}}); }
Type Type::slice_result(Type payload) { return result(std::move(payload),sequence_error()); }
Type Type::integer_parse_error() {return sum("IntegerParseError",{"InvalidSyntax","OutOfRange","TooLong"},{{},{},{}},{{},{},{}});}
Type Type::integer_parse_result(Type target) {return result(std::move(target),integer_parse_error());}
Type Type::float_parse_error() {return sum("FloatParseError",{"InvalidSyntax","OutOfRange","TooLong"},{{},{},{}},{{},{},{}});}
Type Type::float_parse_result(Type target) {return result(std::move(target),float_parse_error());}
Type Type::encoding_error() { return sum("EncodingError",{"InvalidUtf8"},{{"offset"}},{{natural(64)}}); }
Type Type::file_error() {
    return sum("FileError",{"Unavailable","InvalidPath","NotFound","PermissionDenied","NotRegular","TooLarge","InvalidUtf8","IoFailure","TimedOut","NoSpace","PublishedWithCleanupError"},
        {{},{},{},{},{},{},{"offset"},{},{},{},{}},{{},{},{},{},{},{},{natural(64)},{},{},{},{}});
}
Type Type::process_error() {
    return sum("ProcessError",{"Unavailable","InvalidPath","InvalidArgument","NotFound","PermissionDenied",
        "ArgumentsTooLarge","SpawnFailed","IoFailure","TimedOut","OutputLimit"},
        {{},{},{"index"},{},{},{},{},{},{},{}},{{},{},{natural(64)},{},{},{},{},{},{},{}});
}
Type Type::process_status() {
    return sum("ProcessStatus",{"Exited","Signaled"},{{"code"},{"signal"}},{{natural(8)},{natural(32)}});
}
Type Type::process_output() {
    return structure("ProcessOutput",{"status","stdout","stderr"},{process_status(),bytes(),bytes()});
}
Type Type::process_result() {return result(process_output(),process_error());}
Type Type::pipeline_result() {
    auto output=structure("ProcessPipelineOutput",{"statuses","stdout","stderr"},{list(process_status()),bytes(),bytes()});
    auto error=sum("ProcessPipelineError",{"Unavailable","Empty","Stage","Capture"},
        {{},{},{"index","cause"},{"cause"}},{{},{},{natural(64),process_error()},{process_error()}});
    return result(std::move(output),std::move(error));
}
Type Type::console_error() { return sum("ConsoleError",{"Unavailable","WriteFailed"},{{},{"written"}},{{},{natural(64)}}); }
Type Type::console_result() { return result(unit(),console_error()); }
Type Type::decode_result() { return result(text(),encoding_error()); }
Type Type::construction_error() {
    return sum("ConstructionError",{"ConstraintViolation","InvariantViolation"},{{},{}},{{},{}});
}
Type Type::construction_result(Type target) {
    return result(std::move(target),construction_error());
}
Type Type::distinct(std::string name,Type underlying,std::optional<IntegerRange> range) {
    Type result{TypeKind::Distinct};
    result.nominal=std::move(name);
    result.elements.push_back(std::move(underlying));
    result.range=std::move(range);
    return result;
}
bool Type::accepts_range(const llvm::APInt& payload) const {
    if (!range) return true;
    if (!is_distinct() || elements.size()!=1 || !payload.getBitWidth()) return false;
    const auto& base=elements[0];
    if (base.is_big_integer())
        return payload.getSignificantBits()==payload.getBitWidth() && (!range->low || signed_order(payload,*range->low)>=0) &&
            (!range->high || signed_order(payload,*range->high)<=0);
    if (!base.is_fixed_integer() || !range->low || !range->high ||
        payload.getBitWidth()!=base.bits || range->low->getBitWidth()!=base.bits ||
        range->high->getBitWidth()!=base.bits) return false;
    return base.is_signed()?(payload.sge(*range->low) && payload.sle(*range->high)):
        (payload.uge(*range->low) && payload.ule(*range->high));
}
bool Type::well_formed() const {
    llvm::SmallVector<const Type*,16> pending{this};
    while (!pending.empty()) {
        const auto* node=pending.pop_back_val();
        if (!valid_node(*node)) return false;
        for (const auto& child:node->elements) pending.push_back(&child);
        for (const auto& arg:node->type_arguments) pending.push_back(&arg);
    }
    return true;
}
bool Type::indirect_array() const {
    if (!is_array() || !extent || elements.size()!=1) return false;
    // Keep the existing inline ABI for small arrays. Count physical fields
    // without visiting repeated elements or expanding type arguments.
    constexpr std::size_t threshold=4096;
    auto slots=[](auto&& self,const Type& type)->std::size_t {
        if (type.is_list() || type.is_shared() || type.is_callable()) return 1;
        if (type.is_array() && type.elements.size()==1) {
            if (!type.extent) return 1;
            const auto one=self(self,type.elements.front());
            return type.extent>(threshold-1)/one?threshold:1+type.extent*one;
        }
        std::size_t count=1;
        for (const auto& child:type.elements) {
            count+=self(self,child);
            if (count>=threshold) return threshold;
        }
        return count;
    };
    return extent>(threshold-1)/slots(slots,elements.front());
}
std::size_t Type::bigint_leaves() const {
    if (is_heap_slots() || is_callable()) return 0;
    if (is_big_integer()) return 1;
    if (is_array()) return extent*elements[0].bigint_leaves();
    std::size_t n=0;
    for (const auto& e:elements) n+=e.bigint_leaves();
    return n;
}
std::size_t Type::blob_leaves() const {
    if (is_heap_slots() || is_callable()) return 0;
    if (is_blob()) return 1;
    if (is_array()) return extent*elements[0].blob_leaves();
    std::size_t total=0;
    for (const auto& child:elements) total+=child.blob_leaves();
    return total;
}
std::size_t Type::list_leaves() const {
    if (is_callable()) return 1; // nullable hidden environment handle
    if (is_heap_slots()) return 1;
    if (is_array()) return extent*elements[0].list_leaves();
    std::size_t n=0;for (const auto& child:elements) n+=child.list_leaves();return n;
}
bool Type::variable_encoding() const {
    if (is_array() && !extent) return false;
    if (is_big_integer() || is_sum() || is_blob() || is_list() || is_shared() || is_callable()) return true;
    for (const auto& child:elements) if (child.variable_encoding()) return true;
    return false;
}
bool Type::is_result() const {
    return is_sum() && nominal=="Result" && type_arguments.size()==2 &&
        fields.size()==2 && fields[0]=="Ok" && fields[1]=="Err" && variant_fields.size()==2 &&
        variant_fields[0].size()==1 && variant_fields[0][0]=="value" && variant_fields[1].size()==1 && variant_fields[1][0]=="error" &&
        elements.size()==2 && elements[0].is_tuple() && elements[1].is_tuple() &&
        elements[0].elements.size()==1 && elements[1].elements.size()==1 &&
        elements[0].elements[0]==type_arguments[0] && elements[1].elements[0]==type_arguments[1];
}
bool Type::contains_shared() const {
    if (is_callable()) return false;
    if (is_array() && !extent) return false;
    if (is_shared()) return true;
    for (const auto& child:elements) if (child.contains_shared()) return true;
    return false;
}
bool Type::has_list_equality() const {
    if (is_shared() || is_callable() || (is_array() && !extent)) return false;
    if (heap_sequence()) return true;
    for (const auto& child:elements) if (child.has_list_equality()) return true;
    return false;
}
bool Type::has_float_equality() const {
    if (is_shared() || is_callable() || (is_array() && !extent)) return false;
    if (is_float()) return true;
    return std::ranges::any_of(elements,[](const Type& child){return child.has_float_equality();});
}
bool Type::contains_reader() const {
    if (is_reader()) return true;
    for (const auto& child:elements) if (child.contains_reader()) return true;
    for (const auto& arg:type_arguments) if (arg.contains_reader()) return true;
    return false;
}
bool Type::contains_callable() const {
    if (is_array() && !extent) return false;
    if (is_callable()) return true;
    for (const auto& child:elements) if (child.contains_callable()) return true;
    return false;
}
bool Type::equality_defined() const {
    if (is_callable()) return false;
    if (is_shared() || (is_array() && !extent)) return true;
    return std::all_of(elements.begin(),elements.end(),[](const Type& t){return t.equality_defined();});
}
Type Type::callable_abi_result() const {
    std::vector<Type> fields{callable_result()};
    for (std::size_t i=0;i<parameter_count();++i)
        if (parameter_mode(i)==ParameterMode::Inout) fields.push_back(elements[i]);
    return fields.size()==1?callable_result():Type::tuple(std::move(fields));
}
bool Type::callable_widens_to(const Type& target) const {
    return is_callable() && target.is_callable() && elements==target.elements && callable_modes==target.callable_modes &&
        !(callable_effects&~target.callable_effects);
}
void check_entry_identity(const Function& f) {
    if (f.result.contains_reader() || std::any_of(f.parameters.begin(),f.parameters.end(),[](const Binding& p){return p.type.contains_reader();}))
        throw Diagnostic("E_ABI","a reader requires a live owning scope and cannot cross the packed entry ABI",f.span);
    if (f.capture_count) throw Diagnostic("E_ABI","captured function cannot be an external entry",f.span);
    if (f.result.contains_callable() || std::any_of(f.parameters.begin(),f.parameters.end(),[](const Binding& p){return p.type.contains_callable();}))
        throw Diagnostic("E_ABI","function values cannot cross the current packed entry ABI",f.span);
    if (f.result.contains_shared() || std::any_of(f.parameters.begin(),f.parameters.end(),[](const Binding& p){return p.type.contains_shared();}))
        throw Diagnostic("E_ABI","Shared identity cannot cross the current packed entry ABI; use a snapshot or scalar instead",f.span);
}
bool Type::contains_result() const {
    if (is_callable()) return false;
    if (is_array() && !extent) return false;
    if (is_result()) return true;
    for (const auto& child:elements) if (child.contains_result()) return true;
    return false;
}
std::string Type::str() const { return format_name(false); }
std::string Type::display() const { return format_name(true); }
std::string Type::format_name(bool human) const {
    if (human && inferred_errors(*this)) {
        std::string out;
        for (const auto& member:type_arguments) {
            if (!out.empty()) out+=" | ";
            auto label=member.format_name(true);
            out+=member.is_callable()?"("+label+")":label;
        }
        return out;
    }
    if (is_callable()) {
        if (elements.empty()) return "<invalid callable>";
        std::string out="(";
        for (std::size_t i=0;i<parameter_count();++i) {
            if (i) out+=", ";
            switch (parameter_mode(i)) {
            case ParameterMode::Borrow:out+="borrow ";break;
            case ParameterMode::Inout:out+="inout ";break;
            case ParameterMode::Take:out+="take ";break;
            case ParameterMode::Share:out+="share ";break;
            default:break;
            }
            out+=elements[i].format_name(human);
        }
        out+=") -> ";
        out+=callable_result().is_callable()?"("+callable_result().format_name(human)+")":callable_result().format_name(human);
        return out+" effects "+effects_str(callable_effects);
    }
    if (is_shared()) return "Shared["+(elements.size()==1?elements[0].format_name(human):std::string("?"))+"]";
    if (is_list()) return "List["+(elements.size()==1?elements[0].format_name(human):std::string("?"))+"]";
    if (is_array()) return "Array["+(elements.size()==1?elements[0].format_name(human):std::string("?"))+", "+(nominal.empty()?std::to_string(extent):nominal)+"]";
    if (kind==TypeKind::GenericParam) return "$"+std::to_string(bits);
    if (kind==TypeKind::Struct || kind==TypeKind::Named || is_sum() || is_distinct()) {
        std::string out=is_reader()?"Reader":human?display_symbol(nominal):nominal;
        if (!type_arguments.empty()) {
            out+="[";
            for (std::size_t i=0;i<type_arguments.size();++i) { if (i) out+=", "; out+=type_arguments[i].format_name(human); }
            out+="]";
        }
        return out;
    }
    if (kind==TypeKind::Record) {
        std::string out="record(";
        for (std::size_t i=0;i<fields.size();++i) {
            if (i) out+=", ";
            out+=fields[i]+": "+(i<elements.size()?elements[i].format_name(human):"<invalid>");
        }
        return out+")";
    }
    if (is_tuple()) {
        std::string out="(";
        for (std::size_t i=0;i<elements.size();++i) { if (i) out+=", "; out+=elements[i].format_name(human); }
        if (elements.size()==1) out+=",";
        return out+")";
    }
    if (kind==TypeKind::Char) return "Char";
    if (kind==TypeKind::Text) return "Text";
    if (kind==TypeKind::Bytes) return "Bytes";
    if (kind==TypeKind::Unit) return "Unit";
    if (kind==TypeKind::Bool) return "Bool";
    if (kind==TypeKind::BigInt) return "Int";
    if (is_float()) return "Float["+std::to_string(bits)+"]";
    if (!is_fixed_integer()) return "<invalid type>";
    auto underlying=std::string(is_signed()?"Int[":"UInt[")+std::to_string(bits)+"]";
    if (overflow==OverflowPolicy::Wrapping) return "Wrapping["+underlying+"]";
    if (overflow==OverflowPolicy::Saturating) return "Saturating["+underlying+"]";
    if (overflow==OverflowPolicy::Checked) return underlying;
    return "<invalid overflow policy>";
}
Value Value::character(std::uint32_t scalar) {
    if (!utf8::scalar(scalar)) throw Diagnostic("E_VALUE","invalid Unicode scalar");
    return {Type::character(),llvm::APInt(21,scalar)};
}
BlobData::BlobData(std::string bytes) {
    if (!bytes.empty()) storage_=std::make_shared<const Storage>(std::move(bytes));
}
utf8::Scan BlobData::scan() const {
    if (!storage_) return {};
    std::call_once(storage_->scanned,[this]{storage_->scan=utf8::scan(storage_->bytes);});
    return storage_->scan;
}
Value Value::blob(Type type,BlobData data) {
    Value value{std::move(type),llvm::APInt(1,0),{},std::move(data)};
    if (!value.type.is_blob() || !value.well_formed()) throw Diagnostic("E_VALUE","invalid Text or Bytes payload");
    return value;
}
Value Value::callable(Type type,std::uint64_t target) {
    Value value{std::move(type),llvm::APInt(64,target)};
    if (!value.type.is_callable() || !value.well_formed()) throw Diagnostic("E_VALUE","invalid callable reference");
    return value;
}
Value Value::closure(Type type,std::uint64_t target,Value environment) {
    Value value{std::move(type),llvm::APInt(64,target),{std::move(environment)}};
    if (!value.type.is_callable() || !value.well_formed()) throw Diagnostic("E_VALUE","invalid closure environment");
    return value;
}
Value Value::unit() { return {Type::unit(), llvm::APInt(1, 0)}; }
Value Value::boolean(bool value) { return {Type::boolean(), llvm::APInt(1, value)}; }
Value Value::floating(Type type,llvm::APInt bits) {
    if (!type.is_float() || !type.well_formed() || bits.getBitWidth()!=type.bits)
        throw Diagnostic("E_VALUE","invalid Float representation");
    return {std::move(type),std::move(bits)};
}
Value Value::integer(Type type, llvm::APInt bits) {
    if (!type.is_fixed_integer() || !type.well_formed() || bits.getBitWidth() != type.bits)
        throw Diagnostic("E_VALUE", "integer bit pattern does not match its type");
    return {type, std::move(bits)};
}
Value Value::big_integer(llvm::APInt signed_bits) {
    if (!signed_bits.getBitWidth())
        throw Diagnostic("E_VALUE","arbitrary Int requires at least one signed bit");
    unsigned width=signed_bits.getSignificantBits();
    return {Type::big_integer(),signed_bits.sextOrTrunc(width)};
}
Value Value::tuple(std::vector<Value> elements) {
    std::vector<Type> types;
    types.reserve(elements.size());
    for (const auto& v:elements) types.push_back(v.type);
    return product(Type::tuple(std::move(types)),std::move(elements));
}
Value Value::product(Type type,std::vector<Value> elements) {
    Value value{std::move(type),llvm::APInt(1,0),std::move(elements)};
    if (!value.type.is_product() || !value.well_formed()) throw Diagnostic("E_VALUE","invalid product representation");
    return value;
}
Value Value::array(Type type,std::vector<Value> elements) {
    if (type.indirect_array()) {
        if (!type.well_formed() || elements.size()!=type.extent) throw Diagnostic("E_VALUE","invalid Array length");
        auto value=list(Type::list(type.elements[0]),std::move(elements));
        value.type=std::move(type);
        return value;
    }
    Value value{std::move(type),llvm::APInt(1,0),std::move(elements)};
    if (!value.type.is_array() || !value.well_formed()) throw Diagnostic("E_VALUE","invalid Array representation");
    return value;
}
namespace {
std::size_t sat_add(std::size_t a,std::size_t b) {
    return b>SIZE_MAX-a?SIZE_MAX:a+b;
}
std::size_t sat_mul(std::size_t a,std::size_t b) {
    return a && b>SIZE_MAX/a?SIZE_MAX:a*b;
}
std::size_t slot_charge(const Type& t) {
    if (t.indirect_array()) return list_logical_slot_base_charge;
    if (t.is_array()) return sat_add(list_logical_slot_base_charge,sat_mul(t.extent,slot_charge(t.elements[0])));
    if (t.is_storage_product()) {
        std::size_t n=list_logical_slot_base_charge;
        for (std::size_t i=0;i<t.storage_count();++i) n=sat_add(n,slot_charge(t.storage_element(i)));
        return n;
    }
    if (t.is_sum()) {
        std::size_t max=0;
        for (auto& child:t.elements) max=std::max(max,slot_charge(child));
        return sat_add(list_logical_slot_base_charge,max);
    }
    return sat_add(list_logical_slot_base_charge,(static_cast<std::size_t>(t.bits)+7)/8);
}
}
std::size_t list_base_charge(const Type& t,std::size_t n) {return sat_add(list_logical_header_charge,sat_mul(slot_charge(t),n));}
ValueResources& ValueResources::operator+=(const ValueResources& x) {
    bigint=sat_add(bigint,x.bigint);blob=sat_add(blob,x.blob);list=sat_add(list,x.list);
    max_bits=std::max(max_bits,x.max_bits);max_blob=std::max(max_blob,x.max_blob);max_list=std::max(max_list,x.max_list);
    wire_bytes=sat_add(wire_bytes,x.wire_bytes);
    return *this;
}
ValueResources Value::resources() const {
    if (type.is_heap_slots() && list_storage) {
        auto result=list_storage->resources_;
        // Arrays carry the count in their static type, never on the wire.
        if (type.is_array() && result.wire_bytes!=SIZE_MAX) result.wire_bytes-=8;
        return result;
    }
    ValueResources r;
    if (type.is_callable()) {
        if (!elements.empty()) r=elements[0].resources();
        r.wire_bytes=SIZE_MAX;return r;
    }
    if (type.is_big_integer()) {
        r.bigint=static_cast<std::size_t>(bits.getNumWords())*8;r.max_bits=bits.getBitWidth();
        r.wire_bytes=4+(static_cast<std::size_t>(bits.getBitWidth())+7)/8;
    } else if (type.is_blob()) {
        r.blob=std::max<std::size_t>(1,data.size());r.max_blob=data.size();r.wire_bytes=sat_add(8,data.size());
    } else if (type.is_sum()) r.wire_bytes=4;
    else if (type.is_storage_product()) r.wire_bytes=elements.empty()?1:0;
    else r.wire_bytes=(static_cast<std::size_t>(bits.getBitWidth())+7)/8;
    for (const auto& e:elements) r+=e.resources();
    return r;
}
ListStorage::ListStorage(Type element,std::vector<Value> values,bool identity):element_(std::move(element)),values_(std::move(values)),identity_(identity) {
    resources_.list=list_base_charge(element_,values_.size());resources_.max_list=identity?0:values_.size();resources_.wire_bytes=identity?SIZE_MAX:8;
    for (const auto& v:values_) resources_+=v.resources();
}
// shared_ptr invokes this only after the final strong reference is gone.
// Destruction of a slot can trigger more final releases on this thread.
// Link them into the current drain instead of nesting delete expressions.
void ListStorage::dispose(ListStorage* storage) noexcept {
    struct Queue { ListStorage* head{}; bool draining{}; };
    static thread_local Queue queue;
    storage->pending_next_=queue.head;
    queue.head=storage;
    if (queue.draining) return;
    queue.draining=true;
    while (queue.head) {
        auto* current=queue.head;
        queue.head=current->pending_next_;
        delete current;
    }
    queue.draining=false;
}
Value Value::list(Type type,std::vector<Value> values) {
    if (!type.is_list() || !type.well_formed() || values.size()>maximum_list_elements)
        throw Diagnostic("E_VALUE","invalid List representation");
    for (const auto& v:values) {
        if (v.type!=type.elements[0] || !v.well_formed()) throw Diagnostic("E_VALUE","invalid List element");
    }
    auto storage=std::shared_ptr<const ListStorage>(new ListStorage(type.elements[0],std::move(values)),ListStorage::dispose);
    return {std::move(type),llvm::APInt(1,0),{}, {},std::move(storage)};
}
Value Value::shared(Type type,Value payload) {
    if (!type.is_shared() || !type.well_formed() || payload.type!=type.elements[0] || !payload.well_formed())
        throw Diagnostic("E_VALUE","invalid Shared payload");
    std::vector<Value> values;values.push_back(std::move(payload));
    auto storage=std::shared_ptr<const ListStorage>(new ListStorage(type.elements[0],std::move(values),true),ListStorage::dispose);
    return {std::move(type),llvm::APInt(1,0),{}, {},std::move(storage)};
}
const Value& Value::shared_value() const {
    if (!type.is_shared() || !list_storage || !list_storage->identity_) throw Diagnostic("E_VALUE","not a Shared value");
    return list_storage->values_.front();
}
std::span<const Value> Value::items() const {
    if (type.heap_sequence() && list_storage) return list_storage->values_;
    return elements;
}
bool operator==(const Value& a,const Value& b) {
    if (a.type!=b.type || a.bits.getBitWidth()!=b.bits.getBitWidth() || a.bits!=b.bits ||
        a.elements!=b.elements || a.data!=b.data) return false;
    if (a.list_storage==b.list_storage) return true;
    if (a.type.is_shared() || !a.list_storage || !b.list_storage) return false;
    return std::ranges::equal(a.items(),b.items());
}
bool language_equal(const Value& a,const Value& b) {
    if (a.type!=b.type) return false;
    if (!a.type.has_float_equality()) return a==b;
    if (a.type.is_float()) return numeric::as_float(a).compare(numeric::as_float(b))==llvm::APFloat::cmpEqual;
    return a.bits==b.bits && std::ranges::equal(a.items(),b.items(),language_equal);
}
Value Value::distinct(Type type,Value underlying) {
    Value value{std::move(type),llvm::APInt(1,0),{}};
    value.elements.push_back(std::move(underlying));
    if (!value.type.is_distinct() || !value.well_formed()) throw Diagnostic("E_VALUE","invalid distinct value representation");
    return value;
}
Value Value::variant(Type type,std::uint32_t tag,std::vector<Value> elements) {
    Value value{std::move(type),llvm::APInt(32,tag),std::move(elements)};
    if (!value.type.is_sum() || !value.well_formed()) throw Diagnostic("E_VALUE","invalid enum value representation");
    return value;
}
bool invariants_hold(const Type& type,std::span<const Value* const> fields) {
    if (type.invariants.empty()) return true;
    if (fields.size()!=type.elements.size()) return false;
    for (const auto& atom:type.invariants) {
        if (atom.left>=fields.size() || !fields[atom.left]) return false;
        if (atom.checks_emptiness()) {
            const auto& value=*fields[atom.left];
            if (atom.right || atom.constant || !value.type.is_blob() || value.type!=type.elements[atom.left] ||
                value.data.empty()!=(atom.relation==Relation::Empty)) return false;
            continue;
        }
        if ((atom.right && (*atom.right>=fields.size() || !fields[*atom.right])) ||
            (!atom.right && !atom.constant)) return false;
        auto operand=[&](std::uint32_t index,FieldMeasure measure,llvm::APInt& size)->const llvm::APInt& {
            const auto& value=*fields[index];
            if (measure==FieldMeasure::Value) return value.bits;
            size=llvm::APInt(64,measure==FieldMeasure::ByteLength?value.data.size():value.data.scan().scalars);
            return size;
        };
        llvm::APInt left_size,right_size;
        const auto& a=operand(atom.left,atom.left_measure,left_size);
        const auto& b=atom.right?operand(*atom.right,atom.right_measure,right_size):*atom.constant;
        const auto& field_type=type.elements[atom.left];
        int order=0;
        if (field_type.is_big_integer() && a.getBitWidth()!=b.getBitWidth()) {
            // Canonical signed widths strictly order magnitudes within each sign.
            if (a.isNegative()!=b.isNegative()) order=a.isNegative()?-1:1;
            else order=(a.getBitWidth()<b.getBitWidth())!=a.isNegative()?-1:1;
        } else {
            if (a.getBitWidth()!=b.getBitWidth()) return false;
            order=a==b?0:(field_type.is_signed()?a.slt(b):a.ult(b))?-1:1;
        }
        bool ok=false;
        switch (atom.relation) {
        case Relation::Equal: ok=order==0;break;
        case Relation::NotEqual: ok=order!=0;break;
        case Relation::Less: ok=order<0;break;
        case Relation::LessEqual: ok=order<=0;break;
        case Relation::Greater: ok=order>0;break;
        case Relation::GreaterEqual: ok=order>=0;break;
        default: return false;
        }
        if (!ok) return false;
    }
    return true;
}
bool Value::well_formed() const {
    if (!type.well_formed() || !bits.getBitWidth()) return false;
    if (type.is_heap_slots()) return list_storage && list_storage->element_==type.elements[0] &&
        (!type.is_array() || list_storage->values_.size()==type.extent) &&
        list_storage->identity_==type.is_shared() && (!type.is_shared() || list_storage->values_.size()==1) &&
        elements.empty() && data.empty() && bits.getBitWidth()==1 && bits.isZero();
    if (list_storage) return false;
    if (type.is_callable()) return data.empty() && bits.getBitWidth()==64 &&
        (elements.empty() || (elements.size()==1 && elements[0].type.is_shared() &&
         elements[0].type.elements.size()==1 && elements[0].type.elements[0].is_tuple() && elements[0].well_formed()));
    if (type.is_blob())
        return elements.empty() && bits.getBitWidth()==1 && bits.isZero() && (!type.is_text() || !data.scan().error);
    if (!data.empty()) return false;
    if (type.is_char()) return elements.empty() && bits.getBitWidth()==21 && utf8::scalar(static_cast<std::uint32_t>(bits.getZExtValue()));
    if (type.is_sum()) {
        if (bits.getBitWidth()!=32 || bits.getZExtValue()>=type.elements.size()) return false;
        const auto& fields=type.elements[bits.getZExtValue()].elements;
        if (elements.size()!=fields.size()) return false;
        for (std::size_t i=0;i<fields.size();++i)
            if (elements[i].type!=fields[i] || !elements[i].well_formed()) return false;
        return true;
    }
    if (type.is_storage_product()) {
        if (bits.getBitWidth()!=1 || !bits.isZero() || elements.size()!=type.storage_count()) return false;
        for (std::size_t i=0;i<elements.size();++i)
            if (elements[i].type!=type.storage_element(i) || !elements[i].well_formed()) return false;
        if (type.is_distinct()) return type.accepts_range(elements[0].bits);
        if (!type.invariants.empty()) {
            std::vector<const Value*> fields;
            for (const auto& e:elements) fields.push_back(&e);
            return invariants_hold(type,fields);
        }
        return true;
    }
    if (!elements.empty()) return false;
    if (type.is_big_integer()) return bits.getSignificantBits()==bits.getBitWidth();
    return bits.getBitWidth()==(type==Type::unit()?1:type.bits)
        && (type!=Type::unit() || bits.isZero());
}
std::string Value::str() const { return format(nullptr); }
std::string Value::format(const DisplayOverride& display) const {
    if (display) if (auto text=display(*this)) return std::move(*text);
    if (type.is_callable()) return "<function>";
    if (type.is_shared()) return type.display()+"<identity>";
    if (type.is_list()) {
        std::string out="[";
        for (const auto& v:items()) {if (out.size()>1) out+=", ";out+=v.format(display);}
        return out+"]";
    }
    if (type.is_blob() || type.is_char()) {
        std::string out=type.is_char()?"'":type.is_text()?"\"":"b\"";
        std::string char_data;
        if (type.is_char()) utf8::append_scalar(char_data,static_cast<std::uint32_t>(bits.getZExtValue()));
        std::string_view input=type.is_char()?std::string_view(char_data):std::string_view(data);
        constexpr char hex[]="0123456789abcdef";
        bool binary=type==Type::bytes();
        for (std::size_t i=0;i<input.size();) {
            auto n=binary?1u:utf8::width(input,i);
            auto c=binary?static_cast<std::uint32_t>(static_cast<unsigned char>(input[i])):utf8::decode_scalar(input,i);
            if (c=='\\' || (type.is_char()?c=='\'':c=='"')) { out+='\\';out+=static_cast<char>(c); }
            else if (c=='\n') out+="\\n";
            else if (c=='\r') out+="\\r";
            else if (c=='\t') out+="\\t";
            else if ((binary && c>=128) || (c<=255 && utf8::forbidden_source_scalar(c))) {
                out+="\\x";out+=hex[c>>4];out+=hex[c&15];
            } else if (!binary && utf8::forbidden_source_scalar(c)) {
                out+="\\u{";
                std::string digits;
                for (auto v=c;v;v>>=4) digits+=hex[v&15];
                out.append(digits.rbegin(),digits.rend());out+="}";
            } else out.append(input.substr(i,n));
            i+=n;
        }
        return out+(type.is_char()?"'":"\"");
    }
    if (type.is_sum()) {
        auto tag=bits.getZExtValue();
        if (inferred_errors(type)) {
            const auto& cause=elements.at(0);
            return cause.type.display()+"("+cause.format(display)+")";
        }
        std::string out=type.display()+"."+type.fields.at(tag);
        if (elements.empty()) return out;
        out+="(";
        for (std::size_t i=0;i<elements.size();++i) {
            if (i) out+=", ";
            out+=type.variant_fields.at(tag).at(i)+" = "+elements[i].format(display);
        }
        return out+")";
    }
    if (type.is_storage_product()) {
        std::string out=type.is_tuple()?"(":(type.kind==TypeKind::Record?"record(":type.display()+"(");
        auto fields=items();
        for (std::size_t i=0;i<fields.size();++i) {
            if (i) out+=", ";
            if (type.is_named_product()) out+=type.fields[i]+" = ";
            out+=fields[i].format(display);
        }
        if (type.is_tuple() && elements.size()==1) out+=",";
        return out+")";
    }
    if (type == Type::unit()) return "()";
    if (type == Type::boolean()) return bits.isZero() ? "false" : "true";
    if (type.is_float()) return numeric::format_float(*this);
    if (type.is_big_integer() && bits.getBitWidth()>4096) return numeric::format_integer(*this);
    llvm::SmallString<64> result;
    bits.toString(result, 10, type.is_signed());
    return std::string(result);
}

[[noreturn]] void contract_failure(Op op,const Span& span,std::string_view message) {
    std::string description;
    const char* code=nullptr;
    switch (op) {
    case Op::Require: code="E_PRECONDITION"; description="function precondition failed"; break;
    case Op::Ensure: code="E_POSTCONDITION"; description="function postcondition failed"; break;
    case Op::Assert: code="E_ASSERT"; description="assertion failed"; break;
    default: throw Diagnostic("E_INTERNAL","invalid contract failure category",span);
    }
    if (!message.empty()) {
        description+=": ";
        constexpr char hex[]="0123456789abcdef";
        for (unsigned char c:message) {
            // Preserve diagnostic data without embedding NUL or terminal
            // control bytes in the human-readable error message.
            if (c<32 || c==127) {
                description+="\\x";
                description+=hex[c>>4];
                description+=hex[c&15];
            } else description+=static_cast<char>(c);
        }
    }
    throw Diagnostic(code,std::move(description),span);
}

namespace {
// The module owns all bindings throughout verification. Tables describe
// visibility only, including the block-local copy after a transfer.
using Types = std::unordered_map<Reg, const Type*>;
using Functions = std::unordered_map<std::string, const Function*>;
[[noreturn]] void fail(std::string message, const Span& span) {
    throw Diagnostic("E_MIR", std::move(message), span);
}
void check_widths(const Type& type, VerifyLimits limits, const Span& span) {
    if (type.is_fixed_integer() && type.bits > limits.integer_bits)
        throw Diagnostic("E_LIMIT", "integer width exceeds implementation budget: " + type.str(), span);
    if (type.range && type.elements[0].is_big_integer())
        for (const auto* bound:{&type.range->low,&type.range->high})
            if (*bound && (*bound)->getBitWidth()>limits.bigint_bits)
                throw Diagnostic("E_LIMIT","distinct bound exceeds arbitrary Int bit budget",span);
    for (const auto& atom:type.invariants)
        if (atom.constant && type.elements[atom.left].is_big_integer() && atom.constant->getBitWidth()>limits.bigint_bits)
            throw Diagnostic("E_LIMIT","invariant constant exceeds arbitrary Int bit budget",span);
    for (const auto& e:type.elements) check_widths(e,limits,span);
    for (const auto& e:type.type_arguments) check_widths(e,limits,span);
}
void check_type(const Type& type, VerifyLimits limits, const Span& span) {
    if (!type.well_formed()) fail("invalid type or structural type exceeds implementation ceiling",span);
    check_widths(type,limits,span);
}
void check_literal_bits(const Value& v,VerifyLimits limits,const Span& s) {
    auto r=v.resources();
    if (r.max_list>limits.list_elements) throw Diagnostic("E_LIMIT","List literal exceeds element budget",s);
    if (r.max_blob>limits.blob_bytes)
        throw Diagnostic("E_LIMIT","Text/Bytes literal exceeds byte budget",s);
    if (r.max_bits>limits.bigint_bits)
        throw Diagnostic("E_LIMIT","arbitrary Int literal exceeds bit budget",s);

}
void expect(const Type& actual, const Type& expected, const Span& span) {
    if (actual != expected) fail("expected " + expected.str() + ", found " + actual.str(), span);
}
const Type& lookup(const Types& global, const Types& scope, Reg id, const Span& span) {
    auto found = scope.find(id);
    if (found != scope.end()) return *found->second;
    auto parameter = global.find(id);
    if (parameter != global.end()) return *parameter->second;
    fail("register %" + std::to_string(id) + " is not available in this block at this point", span);
}
void define(Types& scope, std::unordered_set<Reg>& ids, const Binding& binding, const Span& span) {
    if (!ids.insert(binding.id).second) fail("duplicate register %" + std::to_string(binding.id), span);
    scope.emplace(binding.id, &binding.type);
}
// Called only after checking SSA visibility, edge arities and types. Each
// parameter joins the width and sign of all its inputs, including
// backedges. Function inputs and unrelated instructions have no bound.
void verify_bit_bounds(const Function& f,const std::vector<const Instruction*>& casts) {
    if (casts.empty()) return;
    using numeric::BitBound;
    struct Node {
        BitBound full{};
        std::optional<BitBound> bound;
        unsigned shift{};
        std::vector<Reg> inputs,users;
        bool visited{},assigned{};
    };
    std::unordered_map<Reg,Node> nodes;
    auto add=[&](const Binding& b) {
        if (b.type.is_fixed_integer())
            nodes[b.id].full={b.type.bits-unsigned(b.type.is_signed()),b.type.is_signed()};
    };
    for (const auto& p:f.parameters) add(p);
    for (const auto& block:f.blocks) {
        for (const auto& p:block.parameters) add(p);
        for (const auto& inst:block.instructions) add(inst.result);
    }
    auto link=[&](Reg arg,Reg dest) {
        nodes.at(dest).inputs.push_back(arg);
        nodes.at(arg).users.push_back(dest);
    };
    for (const auto& block:f.blocks) {
        std::unordered_map<Reg,const Value*> literals;
        for (const auto& inst:block.instructions) {
            if (inst.op==Op::Constant) literals.emplace(inst.result.id,&*inst.literal);
            if (!inst.result.type.is_fixed_integer()) continue;
            const auto id=inst.result.id;
            auto& node=nodes.at(id);
            if (inst.op==Op::BitAnd) {
                for (auto r:inst.operands) {
                    auto it=literals.find(r);
                    if (it==literals.end()) continue;
                    if (auto mask=numeric::mask_bound(*it->second))
                        node.bound=std::min(node.bound.value_or(*mask),*mask);
                }
            } else if (inst.op==Op::Shr) {
                auto it=literals.find(inst.operands[1]);
                if (it!=literals.end()) node.bound=numeric::shift_bound(inst.result.type,*it->second);
            } else if (!node.full.may_be_negative) {
                if (inst.op==Op::Constant) node.bound=numeric::mask_bound(*inst.literal);
                else if (inst.op==Op::BitOr) {
                    for (auto r:inst.operands) link(r,id);
                } else if (inst.op==Op::Shl) {
                    auto it=literals.find(inst.operands[1]);
                    if (it==literals.end()) continue;
                    if (auto n=numeric::left_count(inst.result.type,*it->second)) {
                        node.shift=*n;
                        link(inst.operands[0],id);
                    }
                } else if (inst.op==Op::ConvertExact) {
                    // Only widening is transparent. Narrowing casts are
                    // checked separately, including those on backedges.
                    auto it=nodes.find(inst.operands[0]);
                    if (it!=nodes.end() && !it->second.full.may_be_negative &&
                        it->second.full.bits<=node.full.bits) link(it->first,id);
                }
            }
        }
        for (const auto& edge:block.exit.edges) {
            const auto& params=f.blocks[edge.target].parameters;
            for (std::size_t i=0;i<params.size();++i)
                if (params[i].type.is_fixed_integer()) link(edge.arguments[i],params[i].id);
        }
    }
    // Iterative Kosaraju: evaluate each strongly connected component once,
    // in dependency order, independent of the integer widths.
    auto order=detail::register_finish_order(nodes);
    std::vector<Reg> component;
    while (!order.empty()) {
        auto root=order.back();
        order.pop_back();
        auto& node=nodes.at(root);
        if (node.assigned) continue;
        component.clear();
        component.push_back(root);
        node.assigned=true;
        auto bound=node.bound;
        bool grows=false;
        for (std::size_t i=0;i<component.size();++i) {
            auto& current=nodes.at(component[i]);
            grows|=current.shift!=0;
            for (auto arg:current.inputs) {
                auto& input=nodes.at(arg);
                if (!input.assigned) {
                    input.assigned=true;
                    component.push_back(arg);
                } else if (input.bound) {
                    bound=bound?bound->joined(*input.bound):input.bound;
                }
            }
        }
        // Forwarding and OR only join widths. A positive left shift on a
        // cycle can keep growing. Unseeded cycles give no evidence either.
        if (grows && (component.size()>1 || node.inputs.front()==root)) bound.reset();
        else if (grows && bound) bound=bound->shifted_left(node.shift,node.full.bits);
        for (auto id:component) {
            auto& current=nodes.at(id);
            current.bound=bound.value_or(current.full);
        }
    }
    for (auto cast:casts) {
        if (!nodes.at(cast->operands[0]).bound->fits(cast->result.type))
            fail("exact conversion is not proven by the source type or bit bound",cast->span);
    }
}
void instruction(const Instruction& inst, const Types& global, const Types& scope, const Functions& functions,VerifyLimits limits,
                 const std::unordered_set<Reg>& terminal_owned_inputs,std::vector<const Instruction*>& casts) {
    const auto& s = inst.span;
    if (inst.op==Op::TaskGroup || inst.op==Op::ReadGroup) {
        const auto count=inst.op==Op::TaskGroup?inst.task_callees.size():inst.operands.size();
        if (!inst.joins.valid(count) || bool(inst.joins.checked)!=inst.result.type.is_result())
            fail("invalid task join policy",s);
    } else if (inst.joins.checked) fail("unexpected task joins",s);
    if (inst.op!=Op::TaskGroup && !inst.task_callees.empty()) fail("unexpected task targets",s);
    if (inst.op!=Op::Constant && inst.literal && !has_pattern_operand(inst.op) &&
        !supports_integer_literal(inst.op) && inst.op!=Op::Equal && inst.op!=Op::NotEqual && !is_ordering(inst.op) &&
        inst.op!=Op::Index && inst.op!=Op::GetIndex &&
        inst.op!=Op::FindAnyByte && inst.op!=Op::SkipAnyByte)
        fail("literal attached to non-constant instruction",s);
    if (inst.op != Op::Call && inst.op!=Op::FunctionRef && inst.op!=Op::ClosureCreate && !inst.callee.empty()) fail("callee attached to non-call instruction", s);
    const bool unary_transfer=inst.op==Op::WrapDistinct || inst.op==Op::UnwrapDistinct ||
                              inst.op==Op::Project || inst.op==Op::VariantProject ||
                              inst.op==Op::EncodeUtf8 || inst.op==Op::DecodeUtf8;
    if (!inst.transferred.empty() && (inst.op==Op::Tuple || inst.op==Op::Product || inst.op==Op::MakeVariant ||
                                      inst.op==Op::TryConstruct || inst.op==Op::ReplaceField)) {
        if (inst.result.type.contains_reader()) fail("reader constructor cannot transfer fields",s);
        std::unordered_map<Reg,std::size_t> occurrences;
        for (auto reg:inst.operands) ++occurrences[reg];
        std::size_t next=0;
        for (auto i:inst.transferred) {
            if (i<next || i>=inst.operands.size() || !scope.contains(inst.operands[i]) ||
                occurrences.at(inst.operands[i])!=1)
                fail("constructor transfers require ordered distinct local fields",s);
            next=std::size_t(i)+1;
        }
    } else if (!is_call(inst.op) && !unary_transfer && !inst.transferred.empty()) {
        if ((!is_list_resize(inst.op) && inst.op!=Op::Add && inst.op!=Op::ReplaceIndex) ||
            !inst.result.type.is_list() || inst.transferred.size()!=1 || inst.transferred[0]!=0 ||
            inst.operands.empty() || !scope.contains(inst.operands[0]) ||
            std::count(inst.operands.begin(),inst.operands.end(),inst.operands[0])!=1)
            fail("list transfer requires a distinct local list register at operand zero",s);
    }
    if (inst.op != Op::Project && inst.op!=Op::ReplaceField && inst.op!=Op::MakeVariant && inst.op!=Op::IsVariant && inst.op!=Op::VariantProject && inst.op!=Op::Slice && inst.op!=Op::TrySlice &&
        inst.op!=Op::StreamNext && inst.op!=Op::StreamLineNext && inst.op!=Op::StreamBind && inst.op!=Op::List && inst.op!=Op::Array && inst.index)
        fail("index attached to unrelated instruction",s);
    if (inst.op!=Op::VariantProject && inst.variant) fail("variant tag attached to unrelated instruction",s);
    if (inst.op!=Op::Assert && !inst.diagnostic.empty()) fail("unexpected diagnostic message",s);
    if (inst.diagnostic.size()>65536) throw Diagnostic("E_LIMIT","assertion diagnostic message exceeds implementation budget",s);
    // Resolve every operand before opcode checks, even for malformed MIR.
    llvm::SmallVector<const Type*,4> operands;
    operands.reserve(inst.operands.size());
    for (Reg reg : inst.operands) operands.push_back(&lookup(global, scope, reg, s));
    auto args=operands | std::views::transform([](const Type* t)->const Type& {return *t;});
    auto arity = [&](std::size_t n) {
        if (args.size() != n) fail("instruction has wrong operand count", s);
    };
    auto verify_call_transfers=[&](const auto& signature) {
        if (inst.transferred.empty()) return;
        const auto offset=call_argument_offset(inst.op);
        std::unordered_set<std::uint32_t> positions;
        std::unordered_map<Reg,std::size_t> occurrences;
        for (auto reg:inst.operands) ++occurrences[reg];
        for (auto position:inst.transferred) {
            if (position<offset || position>=args.size() || !positions.insert(position).second)
                fail("invalid call transfer position",s);
            auto mode=signature.parameter_mode(position-offset);
            const auto& t=args[position];
            if (mode!=ParameterMode::Take && !owned_inout(mode,t) && (mode!=ParameterMode::Value || t.contains_reader() ||
                !(t.blob_leaves() || t.bigint_leaves() || t.list_leaves())))
                fail("invalid transfer destination (expected distinct owned parameter)",s);
            auto reg=inst.operands[position];
            if ((!scope.contains(reg) && !terminal_owned_inputs.contains(reg)) || occurrences.at(reg)!=1)
                fail("transfer requires an exclusive owned register (global inputs only on terminal blocks)",s);
        }
    };
    if (unary_transfer && !inst.transferred.empty()) {
        arity(1);
        const bool input_projection=(inst.op==Op::Project || inst.op==Op::VariantProject) &&
                                    terminal_owned_inputs.contains(inst.operands[0]) &&
                                    (args[0].blob_leaves() || args[0].bigint_leaves() || args[0].list_leaves());
        if (inst.transferred.size()!=1 || inst.transferred[0]!=0 ||
            (!scope.contains(inst.operands[0]) && !input_projection) || args[0].contains_reader())
            fail("unary transfer requires an eligible owned register without readers",s);
    }
    switch (inst.op) {
    case Op::Constant:
        arity(0);
        if (!inst.literal) fail("constant has no value", s);
        expect(inst.literal->type, inst.result.type, s);
        if (!inst.literal->well_formed()) fail("constant representation does not match type",s);
        if (inst.result.type.contains_reader()) fail("reader cannot be a MIR constant",s);
        if (inst.result.type.contains_shared() || inst.result.type.contains_callable()) fail("identity or callable cannot be a MIR constant",s);
        check_literal_bits(*inst.literal,limits,s);
        break;
    case Op::List: case Op::Array: {
        const auto& type=inst.result.type;
        if (inst.op==Op::List && !type.is_list()) fail("List constructor requires List result",s);
        if (inst.op==Op::Array && !type.is_array()) fail("array constructor requires Array result",s);
        const auto count=inst.index?*inst.index:args.size();
        if (type.is_array() && count!=type.extent) fail("array constructor length mismatch",s);
        if (type.is_list() && count>limits.list_elements)
            throw Diagnostic("E_LIMIT","List constructor exceeds element budget",s);
        if (inst.index && (!type.heap_sequence() || count<=args.size()))
            fail("invalid expanded sequence length",s);
        bool has_run=false;
        for (const auto& arg:args) {
            if (inst.index && arg.is_list() && arg.elements[0]==type.elements[0]) has_run=true;
            else expect(arg,type.elements[0],s);
        }
        if (inst.index && !has_run) fail("missing packed sequence operand",s);
        break;
    }
    case Op::SharedCreate:
        arity(1);if (!inst.result.type.is_shared()) fail("Shared constructor requires Shared result",s);
        expect(args[0],inst.result.type.elements[0],s);break;
    case Op::SharedGet:
        arity(1);if (!args[0].is_shared()) fail("Shared.get requires Shared",s);
        expect(inst.result.type,args[0].elements[0],s);break;
    case Op::ListRemove:
        arity(2);
        if (!args[0].is_list() || !args[1].is_integer()) fail("remove_at requires List and integer position",s);
        expect(inst.result.type,args[0],s);
        break;
    case Op::ListInsert:
        arity(3);
        if (!args[0].is_list() || !args[1].is_integer()) fail("insert requires List and integer position",s);
        expect(args[2],args[0].sequence_element(),s);expect(inst.result.type,args[0],s);
        break;
    case Op::ListAppendCow:
        if (inst.transferred.empty()) fail("copy-on-write append requires an owned register",s);
        [[fallthrough]];
    case Op::ListAppend:
        arity(2);
        if (!args[0].is_list()) fail("append requires List",s);
        expect(args[1],args[0].sequence_element(),s);expect(inst.result.type,args[0],s);
        break;
    case Op::ReadLE: case Op::ReadBE: {
        if (args.size()==2) expect(args[1],Type::natural(64),s);
        else arity(1);
        expect(args[0],Type::bytes(),s);
        const auto& params=inst.result.type.type_arguments;
        if (params.size()!=1 || !params[0].is_fixed_number())
            fail("byte read requires Option of fixed-width integer or Float",s);
        expect(inst.result.type,Type::option(params[0]),s);
        break;
    }
    case Op::WriteLE: case Op::WriteBE:
        arity(1);
        if (!args[0].is_fixed_number()) fail("byte write requires fixed-width integer or Float",s);
        expect(inst.result.type,Type::bytes(),s);
        break;
    case Op::ArrayToBytes:
        if (args.size()==2) expect(args[1],Type::natural(64),s);
        else arity(1);
        if (!args[0].is_array()) fail("to_bytes requires Array input",s);
        expect(args[0].sequence_element(),Type::natural(8),s);
        expect(inst.result.type,Type::bytes(),s);
        break;
    case Op::BytesToArray:
        arity(1);
        expect(args[0],Type::bytes(),s);
        if (!inst.result.type.is_array()) fail("byte conversion requires Array output",s);
        expect(inst.result.type.sequence_element(),Type::natural(8),s);
        break;
    case Op::ListToArray:
        arity(1);
        if (!args[0].is_list() || !inst.result.type.is_array())
            fail("list conversion requires List input and Array output",s);
        expect(args[0].elements[0],inst.result.type.elements[0],s);
        break;
    case Op::ListLength:
        arity(1);
        if (!args[0].is_list()) fail("length requires List",s);
        expect(inst.result.type,Type::natural(64),s);break;
    case Op::ArrayFill:
        arity(1);
        if (!inst.result.type.is_array()) fail("array fill requires Array result",s);
        expect(args[0],inst.result.type.elements[0],s);
        break;
    case Op::ArrayLength:
        arity(1);
        if (!args[0].is_array()) fail("array length requires Array",s);
        expect(inst.result.type,Type::natural(64),s);
        break;
    case Op::Tuple: case Op::Product:
        if (inst.op==Op::Tuple?!inst.result.type.is_tuple():!inst.result.type.is_named_product())
            fail("product constructor requires its matching product type",s);
        arity(inst.result.type.elements.size());
        for (std::size_t i=0;i<args.size();++i) expect(args[i],inst.result.type.elements[i],s);
        break;
    case Op::Project:
        arity(1);
        if (!args[0].is_product() || !inst.index || *inst.index>=args[0].elements.size())
            fail("product projection requires a statically valid index",s);
        expect(inst.result.type,args[0].elements[*inst.index],s);
        break;
    case Op::ReplaceField:
        arity(2);
        if (args[0].kind!=TypeKind::Struct || !inst.index || *inst.index>=args[0].elements.size()
            || !args[0].mutable_fields[*inst.index]) fail("field replacement requires a mutable nominal field",s);
        expect(args[1],args[0].elements[*inst.index],s);
        expect(inst.result.type,args[0],s);
        break;
    case Op::MakeVariant:
        if (!inst.result.type.is_sum() || !inst.index || *inst.index>=inst.result.type.elements.size())
            fail("invalid enum constructor tag",s);
        arity(inst.result.type.elements[*inst.index].elements.size());
        for (std::size_t i=0;i<args.size();++i) expect(args[i],inst.result.type.elements[*inst.index].elements[i],s);
        break;
    case Op::VariantText:
        arity(1);
        if (!args[0].is_sum() || inferred_errors(args[0])) fail("expected a declared enum",s);
        for (const auto& name:args[0].fields)
            if (utf8::scan(name).error) fail("invalid UTF-8 in enum name",s);
        expect(inst.result.type,Type::text(),s);
        break;
    case Op::IsVariant:
        arity(1);
        if (!args[0].is_sum() || !inst.index || *inst.index>=args[0].elements.size()) fail("invalid enum tag test",s);
        expect(inst.result.type,Type::boolean(),s);
        break;
    case Op::VariantProject:
        arity(1);
        if (!args[0].is_sum() || !inst.variant || *inst.variant>=args[0].elements.size()
            || !inst.index || *inst.index>=args[0].elements[*inst.variant].elements.size()) fail("invalid enum payload projection",s);
        expect(inst.result.type,args[0].elements[*inst.variant].elements[*inst.index],s);
        break;
    case Op::Add: case Op::Sub: case Op::Mul: case Op::FloorDiv: case Op::Mod:
        if (inst.literal) {
            arity(1);
            if (!args[0].is_big_integer()) fail("literal arithmetic requires Int",s);
            expect(inst.result.type,args[0],s);
            expect(inst.literal->type,args[0],s);
            if (!inst.literal->well_formed()) fail("invalid arithmetic literal",s);
            check_literal_bits(*inst.literal,limits,s);
            break;
        }
        if (inst.op==Op::Add && args.size()==2 && (args[0].is_blob() || args[0].is_list())) {
            expect(args[1],args[0],s);expect(inst.result.type,args[0],s);break;
        }
        [[fallthrough]];
    case Op::FloatDiv: case Op::FloatPower:
    case Op::BitAnd: case Op::BitOr: case Op::BitXor:
        arity(2);
        if (inst.op==Op::FloatPower && !args[0].is_float()) fail("floating power requires Float operands",s);
        if (inst.op==Op::FloatDiv && !args[0].is_float()) fail("division with / requires Float operands",s);
        if (!args[0].is_integer() && !(args[0].is_float() &&
            (inst.op==Op::Add || inst.op==Op::Sub || inst.op==Op::Mul || inst.op==Op::FloatDiv || inst.op==Op::FloatPower)))
            fail("operation requires compatible numeric operands",s);
        expect(args[1], args[0], s);
        expect(inst.result.type, args[0], s);
        break;
    case Op::Shl: case Op::Shr:
        arity(2);
        if (!args[0].is_integer() || !args[1].is_integer()) fail("shift requires integer operands",s);
        expect(inst.result.type,args[0],s);
        break;
    case Op::Neg: case Op::BitNot:
        arity(1);
        if (!args[0].is_integer() && !(inst.op==Op::Neg && args[0].is_float())) fail("operation requires a numeric operand of the appropriate kind",s);
        expect(inst.result.type,args[0],s);
        break;
    case Op::Less: case Op::LessEqual: case Op::Greater: case Op::GreaterEqual:
    case Op::Equal: case Op::NotEqual:
        arity(inst.literal?1:2);
        if (is_ordering(inst.op)) {
            if (!args[0].is_integer() && !args[0].is_float() && !args[0].is_blob() && !args[0].is_char())
                fail("ordering requires same-type numbers, Text, Bytes or Char",s);
        } else if (!args[0].equality_defined()) fail("function values do not define equality",s);
        if (inst.literal) {
            if (!args[0].is_big_integer() && !(args[0].is_blob() && !is_ordering(inst.op)))
                fail("unsupported literal comparison",s);
            expect(inst.literal->type,args[0],s);
            if (!inst.literal->well_formed()) fail("invalid comparison literal",s);
            check_literal_bits(*inst.literal,limits,s);
            expect(inst.result.type,Type::boolean(),s);
            break;
        }
        expect(args[1], args[0], s);
        expect(inst.result.type, Type::boolean(), s);
        break;
    case Op::ConvertExact:
        arity(1);
        if (!numeric::domain_included(args[0],inst.result.type)) {
            if (!args[0].is_fixed_integer() || !inst.result.type.is_fixed_integer())
                fail("exact conversion is not proven by the source type",s);
            casts.push_back(&inst);
        }
        break;
    case Op::CodePoint:
        arity(1);expect(args[0],Type::character(),s);expect(inst.result.type,Type::natural(32),s);break;
    case Op::JoinList:
        arity(2);
        if (!args[0].is_blob()) fail("join separator must be Text or Bytes",s);
        expect(args[1],Type::list(args[0]),s);
        expect(inst.result.type,args[0],s);break;
    case Op::TextJoin:
        if (args.size()<2 || args.size()>maximum_text_join_parts) fail("invalid TextJoin arity",s);
        expect(inst.result.type,Type::text(),s);
        for (const auto& arg:args) expect(arg,Type::text(),s);
        break;
    case Op::FloatText:
        arity(1);
        if (!args[0].is_float()) fail("Float formatting expects a Float operand",s);
        expect(inst.result.type,Type::text(),s);
        break;
    case Op::ParseInt:
        arity(1);
        if (!args[0].is_blob()) fail("Integer parse expects Text or Bytes",s);
        if (!inst.result.type.is_result() || !inst.result.type.type_arguments[0].is_fixed_integer() ||
            inst.result.type.type_arguments[1]!=Type::integer_parse_error())
            fail("Integer parse expects Result[fixed integer, IntegerParseError]",s);
        break;
    case Op::ParseFloat:
        arity(1);
        if (!args[0].is_blob()) fail("Float parse expects Text or Bytes",s);
        if (!inst.result.type.is_result() || !inst.result.type.type_arguments[0].is_float() ||
            inst.result.type.type_arguments[1]!=Type::float_parse_error())
            fail("Float parse expects Result[Float, FloatParseError]",s);
        break;
    case Op::IntegerText:
        arity(1);
        if (!args[0].is_integer()) fail("integer formatting expects an integer",s);
        expect(inst.result.type,Type::text(),s);
        break;
    case Op::CharText:
        arity(1);expect(args[0],Type::character(),s);expect(inst.result.type,Type::text(),s);break;
    case Op::SearchBound:
        arity(3);for (const auto& t:args) expect(t,Type::natural(64),s);
        expect(inst.result.type,Type::natural(64),s);break;
    case Op::RelativeHit:
        arity(2);expect(args[0],Type::option(Type::natural(64)),s);expect(args[1],Type::natural(64),s);
        expect(inst.result.type,args[0],s);break;
    case Op::ClampOffset:
        arity(2);expect(args[0],Type::natural(64),s);expect(args[1],Type::natural(64),s);
        expect(inst.result.type,Type::natural(64),s);break;
    case Op::ViewIndex: case Op::CheckedViewIndex:
        arity(3);
        expect(args[0],Type::natural(64),s);expect(args[1],Type::natural(64),s);
        if (!args[2].is_integer()) fail("range index must be an integer",s);
        expect(inst.result.type,Type::natural(64),s);
        break;
    case Op::CheckIndex:
        arity(2);
        if (!args[0].is_collection() || !args[1].is_integer()) fail("invalid writable index operand",s);
        expect(inst.result.type,Type::natural(64),s);
        break;
    case Op::ReplaceIndex:
        arity(3);
        if (!args[0].is_collection() || !args[1].is_integer()) fail("invalid array replacement index",s);
        expect(args[2],args[0].sequence_element(),s);
        expect(inst.result.type,args[0],s);
        break;
    case Op::Index: case Op::GetIndex: {
        arity(inst.literal?1:2);
        if (inst.literal) {
            if (!args[0].is_blob() || !inst.literal->type.is_big_integer() || !inst.literal->well_formed())
                fail("literal index requires Text or Bytes and a canonical Int",s);
            check_literal_bits(*inst.literal,limits,s);
        } else if ((!args[0].is_blob() && !args[0].is_collection()) || !args[1].is_integer())
            fail("invalid sequence index operand",s);
        auto element=args[0].sequence_element();
        expect(inst.result.type,inst.op==Op::GetIndex?Type::option(element):element,s);break;
    }
    case Op::Slice: case Op::TrySlice:
        if (!inst.index || *inst.index>7) fail("invalid slice presence mask",s);
        arity(1+std::popcount(*inst.index));
        if (!args[0].is_blob() && !args[0].is_collection()) fail("slice requires Text, Bytes, Array or List",s);
        for (std::size_t i=1;i<args.size();++i) if (!args[i].is_integer()) fail("slice bound must be integer",s);
        expect(inst.result.type,inst.op==Op::TrySlice?Type::slice_result(args[0].slice_type()):args[0].slice_type(),s);break;
    case Op::RangeAdvance:
        if (args.size()==4) expect(args[3],Type::natural(64),s);
        else arity(3);
        if (!args[0].is_integer() || !args[2].is_integer()) fail("range advancement requires integers",s);
        expect(args[1],args[0],s);expect(inst.result.type,args[0],s);break;
    case Op::TrimText: case Op::AsciiLower:
        arity(1);expect(args[0],Type::text(),s);expect(inst.result.type,Type::text(),s);break;
    case Op::SplitOnce: case Op::RSplitOnce: case Op::StripPrefix: case Op::StripSuffix:
    case Op::EqIgnoreAsciiCase: case Op::StartsWith: case Op::EndsWith: case Op::ContainsText:
    case Op::FindBytes: case Op::RFindBytes: {
        const bool search=inst.op==Op::FindBytes || inst.op==Op::RFindBytes;
        const auto count=inst.literal?1u:2u;
        if ((search || inst.op==Op::EqIgnoreAsciiCase) && args.size()==count+2 && args[0]==Type::bytes()) {
            expect(args[count],Type::natural(64),s);
            expect(args[count+1],Type::natural(64),s);
        } else if (search && args.size()==count+1) expect(args[count],Type::natural(64),s);
        else arity(count);
        if (!args[0].is_blob()) fail("pattern receiver must be Text or Bytes",s);
        if (inst.literal) {
            expect(inst.literal->type,args[0],s);
            if (!inst.literal->well_formed()) fail("invalid pattern literal",s);
            check_literal_bits(*inst.literal,limits,s);
        } else expect(args[1],args[0],s);
        if (search) expect(inst.result.type,Type::option(Type::natural(64)),s);
        else if (inst.op==Op::SplitOnce || inst.op==Op::RSplitOnce)
            expect(inst.result.type,Type::option(Type::tuple({args[0],args[0]})),s);
        else if (inst.op==Op::StripPrefix || inst.op==Op::StripSuffix)
            expect(inst.result.type,Type::option(args[0]),s);
        else expect(inst.result.type,Type::boolean(),s);
        break;
    }
    case Op::TextByteSlice:
        arity(3);expect(args[0],Type::text(),s);
        expect(args[1],Type::natural(64),s);expect(args[2],Type::natural(64),s);
        expect(inst.result.type,Type::option(Type::text()),s);break;
    case Op::PreviousField: case Op::TextBounds: {
        if (inst.op==Op::PreviousField) arity(2);
        const auto u64=Type::natural(64);
        const auto pair=Type::tuple({u64,u64});
        if (args.size()==2) expect(args[1],u64,s);
        else arity(1);
        expect(args[0],Type::text(),s);
        expect(inst.result.type,args.size()==1?pair:Type::option(pair),s);
        break;
    }
    case Op::TextNext:
        arity(2);expect(args[0],Type::text(),s);expect(args[1],Type::natural(64),s);
        expect(inst.result.type,Type::tuple({Type::character(),Type::natural(64)}),s);break;
    case Op::JsonQuote:
        arity(1);expect(args[0],Type::text(),s);expect(inst.result.type,Type::text(),s);break;
    case Op::JsonReadString:
        arity(2);expect(args[0],Type::bytes(),s);expect(args[1],Type::natural(64),s);
        expect(inst.result.type,Type::option(Type::tuple({Type::text(),Type::natural(64)})),s);break;
    case Op::FindAnyByte: case Op::SkipAnyByte:
        if (inst.literal) {
            if (args.empty() || args.size()>3) arity(1);
            for (std::size_t i=1;i<args.size();++i) expect(args[i],Type::natural(64),s);
            expect(args[0],Type::bytes(),s);
            expect(inst.literal->type,Type::bytes(),s);
            if (!inst.literal->well_formed() || inst.literal->data.size()!=256 ||
                std::any_of(inst.literal->data.bytes().begin(),inst.literal->data.bytes().end(),
                            [](unsigned char flag){return flag>1;}))
                fail("invalid static byte membership table",s);
            expect(inst.result.type,inst.op==Op::SkipAnyByte?Type::natural(64):Type::option(Type::natural(64)),s);
            break;
        }
        if (args.size()<2 || args.size()>4) arity(2);
        for (std::size_t i=2;i<args.size();++i) expect(args[i],Type::natural(64),s);
        expect(args[0],Type::bytes(),s);expect(args[1],Type::bytes(),s);
        expect(inst.result.type,inst.op==Op::SkipAnyByte?Type::natural(64):Type::option(Type::natural(64)),s);break;
    case Op::CountByte:
        arity(2);expect(args[0],Type::bytes(),s);expect(args[1],Type::natural(8),s);
        expect(inst.result.type,Type::natural(64),s);break;
    case Op::ByteLength: case Op::ScalarLength:
        arity(1);
        if (!args[0].is_blob() || (inst.op==Op::ScalarLength && !args[0].is_text()))
            fail("invalid Text/Bytes length operand",s);
        expect(inst.result.type,Type::natural(64),s);
        break;
    case Op::EncodeUtf8:
        arity(1);expect(args[0],Type::text(),s);expect(inst.result.type,Type::bytes(),s);break;
    case Op::ConsoleWrite: case Op::ConsoleWriteLine: case Op::ConsoleWriteBytes:
    case Op::StderrWrite: case Op::StderrWriteLine: case Op::StderrWriteBytes:
        arity(1);expect(args[0],writes_bytes(inst.op)?Type::bytes():Type::text(),s);expect(inst.result.type,Type::console_result(),s);break;
    case Op::ProcessPipeline:
        if (args.size()==4) expect(args[3],Type::natural(64),s);
        else if (args.size()!=3) arity(2);
        if (args.size()>2) expect(args[2],Type::bytes(),s);
        expect(args[0],Type::list(Type::list(Type::text())),s);
        if (args[1]!=Type::option(Type::natural(32))) expect(args[1],Type::natural(32),s);
        expect(inst.result.type,Type::pipeline_result(),s);break;
    case Op::Child: {
        const auto u64=Type::natural(64),timeout=Type::option(Type::natural(32));
        if (args.size()==5) {
            expect(args[0],Type::text(),s);expect(args[1],Type::list(Type::text()),s);
            expect(args[2],timeout,s);expect(args[3],Type::bytes(),s);expect(args[4],u64,s);
        } else {
            if (args.size()==2) expect(args[1],timeout,s);
            else arity(1);
            expect(args[0],u64,s);
        }
        expect(inst.result.type,args.size()==2?Type::tuple({u64,u64,Type::bytes()}):Type::tuple({u64,u64}),s);
        break;
    }
    case Op::ProcessCapture:
        if (args.size()==5) expect(args[4],Type::natural(64),s);
        else if (args.size()!=4) arity(3);
        if (args.size()>3) expect(args[3],Type::bytes(),s);
        expect(args[0],Type::text(),s);expect(args[1],Type::list(Type::text()),s);
        if (args[2]!=Type::option(Type::natural(32))) expect(args[2],Type::natural(32),s);
        expect(inst.result.type,Type::process_result(),s);break;
    case Op::TaskGroup: {
        const auto& targets=inst.task_callees;
        if (targets.size()<2 || targets.size()>16) fail("invalid task count",s);
        std::vector<Type> results;
        std::size_t offset=0;
        for (const auto& name:targets) {
            auto it=functions.find(name);
            if (it==functions.end()) fail("unknown task function",s);
            const auto& target=*it->second;
            if (target.declared_result().returns_reader() || target.capture_count || target.implicit_script || name==cell_function_name)
                fail("invalid task target",s);
            for (std::size_t i=0;i<target.parameters.size();++i) {
                if (offset>=args.size()) fail("missing task argument",s);
                auto mode=target.parameter_mode(i);
                if (mode!=ParameterMode::Value && mode!=ParameterMode::Borrow && mode!=ParameterMode::Take)
                    fail("invalid task argument mode",s);
                if (mode==ParameterMode::Take && target.parameters[i].type.contains_reader())
                    fail("cannot transfer a reader to a task",s);
                expect(args[offset++],target.parameters[i].type,s);
            }
            if (inst.joins.propagates(results.size())) {
                if (!target.result.is_result()) fail("propagating task must return Result",s);
                const auto& from=target.result.type_arguments[1];
                const auto& to=inst.result.type.type_arguments[1];
                if (from!=to) {
                    if (!inferred_errors(to)) fail("incompatible task error boundary",s);
                    auto require_member=[&](const Type& cause) {
                        if (!error_tag(to,cause)) fail("task error missing from group",s);
                    };
                    if (inferred_errors(from)) {
                        for (const auto& member:from.elements) {
                            if (!member.is_tuple() || member.elements.size()!=1) fail("invalid task error payload",s);
                            require_member(member.elements.front());
                        }
                    } else require_member(from);
                }
                results.push_back(target.result.type_arguments[0]);
            } else results.push_back(target.result);
        }
        arity(offset);
        auto expected=Type::tuple(std::move(results));
        if (inst.result.type.is_result()) expected=Type::result(expected,inst.result.type.type_arguments[1]);
        expect(inst.result.type,expected,s);
        break;
    }
    case Op::ReadGroup: {
        const auto& result=inst.result.type;
        bool propagate=result.is_result();
        const auto& tuple=propagate?result.type_arguments.at(0):result;
        if (propagate) expect(result,Type::result(tuple,Type::file_error()),s);
        if (!tuple.is_tuple() || tuple.elements.size()!=args.size() || args.size()<2 || args.size()>16)
            fail("invalid task group shape",s);
        for (std::size_t i=0;i<args.size();++i) {
            expect(args[i],Type::text(),s);
            auto type=tuple.elements[i];
            if (inst.joins.propagates(i) ? !type.is_blob() :
                type!=Type::result(Type::text(),Type::file_error()) && type!=Type::result(Type::bytes(),Type::file_error()))
                fail("invalid file task result",s);
        }
        break;
    }
    case Op::StdinBegin: {
        // Optional UInt[64] size, then optional UInt[32] or Option[UInt[32]] timeout.
        const bool sized=!args.empty() && args[0]==Type::natural(64);
        if (args.size()>std::size_t(sized)+1) fail("invalid stdin reader arguments",s);
        if (args.size()>std::size_t(sized) && args.back()!=Type::option(Type::natural(32)))
            expect(args.back(),Type::natural(32),s);
        expect(inst.result.type,Type::unit(),s);break;
    }
    case Op::StreamBegin:
        if (args.size()==2) expect(args[1],Type::natural(64),s);
        else arity(1);
        expect(args[0],Type::text(),s);
        expect(inst.result.type,Type::unit(),s);break;
    case Op::StreamBind:
        if (!inst.index || *inst.index>SYNTREL_HANDOFF_TEXT) fail("invalid reader mode",s);
        if (!args.empty()) {
            arity(1);
            if (*inst.index!=2) fail("only line readers accept a byte limit",s);
            expect(args[0],Type::natural(64),s);
        }
        expect(inst.result.type,Type::reader(*inst.index==0 || *inst.index==SYNTREL_HANDOFF_BYTES),s);
        break;
    case Op::ReaderNext:
        arity(1);
        if (args[0]!=Type::reader(true) && args[0]!=Type::reader(false))
            fail("expected a reader capability",s);
        expect(inst.result.type,Type::option(Type::result(args[0].type_arguments[0],Type::file_error())),s);
        break;
    case Op::StreamLineNext:
        if (!args.empty()) {arity(1);expect(args[0],Type::natural(64),s);}
        expect(inst.result.type,Type::option(Type::result(Type::text(),Type::file_error())),s);break;
    case Op::StreamNext:
        arity(0);
        if (inst.result.type!=Type::option(Type::result(Type::bytes(),Type::file_error())))
            expect(inst.result.type,Type::option(Type::result(Type::text(),Type::file_error())),s);
        break;
    case Op::StreamEnd: case Op::StreamEndParent:
        arity(0);expect(inst.result.type,Type::unit(),s);break;
    case Op::AtomicLoad: case Op::AtomicStore: case Op::AtomicAdd:
    case Op::AtomicSwap: case Op::AtomicCas:
        arity(atomic_arity(inst.op));
        if (!atomic_target(args[0])) fail("invalid atomic word target",s);
        for (std::size_t n=1;n<args.size();++n) expect(args[n],Type::natural(64),s);
        expect(inst.result.type,inst.op==Op::AtomicStore?Type::unit():Type::natural(64),s);
        break;
    case Op::VirtProcessId: case Op::VirtUserRead:
        arity(0);
        expect(inst.result.type,Type::natural(64),s);
        break;
    case Op::VirtUserBatch:
        arity(1);
        expect(args[0],Type::natural(64),s);
        expect(inst.result.type,Type::natural(64),s);
        break;
    case Op::VirtUserWrite:
        arity(2);
        expect(args[0],Type::array(Type::natural(8),64),s);
        expect(args[1],Type::natural(64),s);
        expect(inst.result.type,Type::natural(64),s);
        break;
    case Op::VirtUartRead: case Op::VirtUartStatus: case Op::VirtUartWrite: case Op::VirtTime: case Op::VirtCompare:
    case Op::VirtSignal: case Op::VirtClearIpi: {
        const auto& reg=*virt_register(inst.op);
        arity(reg.argument_bits()?1:0);
        if (reg.argument_bits()) expect(args[0],Type::natural(reg.argument_bits()),s);
        expect(inst.result.type,reg.read?Type::natural(reg.bits):Type::unit(),s);
        break;
    }
    case Op::TcpClient: case Op::Tcp: {
        if (inst.op==Op::TcpClient) arity(3);
        const auto u64=Type::natural(64);
        if (args.size()==6) {
            expect(args[3],u64,s);
            expect(args[4],Type::bytes(),s);
            expect(args[5],Type::list(Type::bytes()),s);
        } else if (args.size()==5) {
            expect(args[3],u64,s);
            expect(args[4],u64,s);
        } else if (args.size()==4) expect(args[3],Type::bytes(),s);
        else arity(3);
        expect(args[0],Type::bytes(),s);expect(args[1],u64,s);expect(args[2],u64,s);
        expect(inst.result.type,Type::tuple({u64,u64,Type::bytes()}),s);
        break;
    }
    case Op::FilesReadText: case Op::FilesReadBytes:
        if (args.size()==2) expect(args[1],Type::natural(64),s);
        else arity(1);
        expect(args[0],Type::text(),s);
        expect(inst.result.type,Type::result(inst.op==Op::FilesReadText?Type::text():Type::bytes(),Type::file_error()),s);
        break;
    case Op::FilesReadAt:
        arity(3);
        expect(args[0],Type::text(),s);
        expect(args[1],Type::natural(64),s);
        expect(args[2],Type::natural(64),s);
        expect(inst.result.type,Type::result(Type::bytes(),Type::file_error()),s);
        break;
    case Op::FilesAppendBytes: case Op::FilesReplaceBytes:
        if (inst.op==Op::FilesReplaceBytes || args.size()==4) {
            arity(4);
            expect(args[3],Type::bytes(),s);
        } else arity(3);
        expect(args[0],Type::text(),s);
        if (args[1]!=Type::list(Type::bytes())) expect(args[1],Type::bytes(),s);
        expect(args[2],Type::natural(64),s);
        expect(inst.result.type,Type::result(Type::boolean(),Type::file_error()),s);
        break;
    case Op::FilesWriteText: case Op::FilesWriteBytes:
        if (args.size()==3) expect(args[2],Type::boolean(),s);
        else arity(2);
        expect(args[0],Type::text(),s);
        if (inst.op==Op::FilesWriteText || args[1]!=Type::list(Type::bytes()))
            expect(args[1],inst.op==Op::FilesWriteText?Type::text():Type::bytes(),s);
        expect(inst.result.type,Type::result(Type::unit(),Type::file_error()),s);
        break;
    case Op::DecodeRange:
        arity(3);expect(args[0],Type::bytes(),s);
        expect(args[1],Type::natural(64),s);expect(args[2],Type::natural(64),s);
        expect(inst.result.type,Type::decode_result(),s);break;
    case Op::DecodeUtf8:
        arity(1);expect(args[0],Type::bytes(),s);expect(inst.result.type,Type::decode_result(),s);break;
    case Op::TryConstruct: {
        if (!inst.result.type.is_result() || inst.result.type.type_arguments[1]!=Type::construction_error())
            fail("try construction requires canonical Result construction error",s);
        const auto& target=inst.result.type.type_arguments[0];
        if (target.is_reader()) fail("reader must be bound to an active stream",s);
        if (!target.is_distinct() && target.kind!=TypeKind::Struct)
            fail("try construction requires a nominal product or distinct target",s);
        arity(target.elements.size());
        for (std::size_t i=0;i<args.size();++i) {
            expect(args[i],target.elements[i],s);
            if ((target.range || !target.invariants.empty()) && args[i].contains_result())
                fail("potentially rejected construction cannot discard a result-bearing field",s);
        }
        break;
    }
    case Op::TryConvert: {
        arity(1);
        if (!args[0].is_integer() || !inst.result.type.is_result() ||
            inst.result.type.type_arguments[1]!=Type::conversion_error())
            fail("try conversion requires integer source and canonical Result error",s);
        const auto& target=inst.result.type.type_arguments[0];
        if (target.is_reader()) fail("cannot convert an integer into a reader",s);
        const auto& base=target.is_distinct()?target.elements[0]:target;
        if (!base.is_integer() && !target.is_char()) fail("try conversion requires integer or Char target",s);
        break;
    }
    case Op::WrapDistinct:
        arity(1);
        if (inst.result.type.is_reader()) fail("reader must be bound to an active stream",s);
        if (!inst.result.type.is_distinct()) fail("distinct constructor requires a distinct result",s);
        expect(args[0],inst.result.type.elements[0],s);
        break;
    case Op::UnwrapDistinct:
        arity(1);
        if (args[0].is_reader()) fail("cannot expose a reader token",s);
        if (!args[0].is_distinct()) fail("distinct unwrap requires a distinct operand",s);
        expect(inst.result.type,args[0].elements[0],s);
        break;
    case Op::Require: case Op::Ensure: case Op::Assert:
        arity(1);
        expect(args[0],Type::boolean(),s);
        expect(inst.result.type,Type::unit(),s);
        break;
    case Op::Not:
        arity(1);
        expect(args[0], Type::boolean(), s);
        expect(inst.result.type, Type::boolean(), s);
        break;
    case Op::FunctionRef: case Op::ClosureCreate: {
        if (!inst.result.type.is_callable()) fail("function reference requires callable result type",s);
        auto callee=functions.find(inst.callee);
        if (callee==functions.end()) fail("unknown function reference target",s);
        const auto& f=*callee->second;const auto& t=inst.result.type;
        if (f.declared_result().returns_reader()) fail("reader factory cannot be a function value",s);
        if (f.implicit_script) fail("root script is not a callable value",s);
        if (f.name==cell_function_name) fail("REPL cell is not a callable value",s);
        if ((inst.op==Op::FunctionRef && f.capture_count) || (inst.op==Op::ClosureCreate && !f.capture_count))
            fail("function reference environment kind mismatch",s);
        arity(f.capture_count);
        for (std::size_t i=0;i<f.capture_count;++i)
            expect(args[i],f.parameters[f.visible_parameter_count()+i].type,s);
        if (t.parameter_count()!=f.visible_parameter_count()) fail("function reference parameter count mismatch",s);
        for (std::size_t i=0;i<f.visible_parameter_count();++i) {
            expect(t.elements[i],f.parameters[i].type,s);
            if (t.parameter_mode(i)!=f.parameter_mode(i)) fail("function reference parameter mode mismatch",s);
        }
        expect(t.callable_result(),f.declared_result(),s);
        expect(t.callable_abi_result(),f.result,s);
        break;
    }
    case Op::FunctionWiden:
        arity(1);
        if (!args[0].callable_widens_to(inst.result.type)) fail("invalid function effect widening",s);
        break;
    case Op::CallIndirect: {
        if (args.empty() || !args[0].is_callable()) fail("indirect call requires a callable operand",s);
        const auto& callable=args[0];
        arity(callable.parameter_count()+1);
        for (std::size_t i=0;i<callable.parameter_count();++i) expect(args[i+1],callable.elements[i],s);
        expect(inst.result.type,callable.callable_abi_result(),s);
        verify_call_transfers(callable);
        break;
    }
    case Op::Call: {
        auto callee = functions.find(inst.callee);
        if (callee == functions.end()) fail("unknown function '" + inst.callee + "'", s);
        const Function& f = *callee->second;
        if (f.implicit_script) fail("root script is not callable",s);
        if (f.name==cell_function_name) fail("REPL cell is not callable",s);
        if (f.capture_count) fail("captured function requires a verified closure",s);
        arity(f.parameters.size());
        for (std::size_t i=0; i<args.size(); ++i) expect(args[i], f.parameters[i].type, s);
        expect(inst.result.type, f.result, s);
        verify_call_transfers(f);
        break;
    }
    default: fail("unknown MIR operation", s);
    }
}
// The verifier has already removed transferred occurrences from scope. Function
// inputs (including loans) never enter it. Keep every successor's arguments live.
void schedule_releases(Block& block,Types& scope) {
    block.releases.clear();
    if (block.instructions.size()<2) return;
    if (block.exit.value) scope.erase(*block.exit.value);
    for (const auto& edge:block.exit.edges)
        for (auto reg:edge.arguments) scope.erase(reg);
    auto owns=[](const Type& t) {
        return t.blob_leaves() || t.bigint_leaves() || t.list_leaves();
    };
    // Batch dead owners just before the next allocation or call. If no such
    // instruction follows, the ordinary edge transaction can drop them for free.
    auto next=block.instructions.size();
    auto last=[&](Reg r) {
        auto it=scope.find(r);
        if (it==scope.end()) return;
        const auto& t=*it->second;
        if (next<block.instructions.size() && owns(t) && !t.contains_reader())
            block.releases.emplace_back(next,r);
        scope.erase(it);
    };
    for (auto i=block.instructions.size();i--;) {
        const auto& inst=block.instructions[i];
        last(inst.result.id); // an unused result dies immediately after its definition
        for (auto r:inst.operands) last(r);
        if (is_call(inst.op) || owns(inst.result.type)) next=i;
    }
    std::reverse(block.releases.begin(),block.releases.end());
}
void terminator(const Terminator& exit, const Function& f, const Types& global, const Types& scope) {
    const auto& s = exit.span;
    switch (exit.kind) {
    case ExitKind::MatchFailure:
        if (exit.value || !exit.edges.empty()) fail("malformed match failure",s);
        break;
    case ExitKind::Return:
        if (!exit.value || !exit.edges.empty()) fail("malformed return", s);
        expect(lookup(global, scope, *exit.value, s), f.result, s);
        break;
    case ExitKind::Jump:
        if (exit.value || exit.edges.size() != 1) fail("malformed jump", s);
        break;
    case ExitKind::Branch:
        if (!exit.value || exit.edges.size() != 2) fail("malformed branch", s);
        expect(lookup(global, scope, *exit.value, s), Type::boolean(), s);
        break;
    default: fail("unknown MIR terminator", s);
    }
    for (const auto& edge : exit.edges) {
        if (edge.target >= f.blocks.size() || edge.target == 0) fail("invalid edge target (entry is not re-enterable)", s);
        const auto& params = f.blocks[edge.target].parameters;
        if (edge.arguments.size() != params.size()) fail("edge argument count does not match target parameters", s);
        for (std::size_t i=0; i<params.size(); ++i)
            expect(lookup(global, scope, edge.arguments[i], s), params[i].type, s);
    }
}
}

void verify_effects(Module&,std::size_t work_limit);
VerifiedModule VerifiedModule::verify(Module module, VerifyLimits limits) {
    if (limits.list_elements>maximum_list_elements) throw Diagnostic("E_LIMIT","List element budget exceeds implementation ceiling");
    if (limits.blob_bytes>maximum_blob_bytes)
        throw Diagnostic("E_LIMIT","Text/Bytes literal budget exceeds implementation ceiling");
    if (limits.bigint_bits>maximum_bigint_bits)
        throw Diagnostic("E_LIMIT","arbitrary Int compile-time bit budget exceeds implementation ceiling");
    Functions functions;
    std::unordered_map<std::string,const Type*> nominals;
    auto register_type=[&](auto&& self,const Type& t,const Span& span)->void {
        if (t.kind==TypeKind::Struct || t.is_sum() || t.is_distinct()) {
            auto key=t.str();
            auto [it,inserted]=nominals.emplace(key,&t);
            if (!inserted && *it->second!=t)
                fail("inconsistent nominal definition of '"+key+"'",span);
        }
        for (const auto& e:t.elements) self(self,e,span);
        for (const auto& e:t.type_arguments) self(self,e,span);
    };
    auto verify_type=[&](const Type& t,const Span& span) {
        check_type(t,limits,span);
        register_type(register_type,t,span);
    };
    for (const auto& f : module.functions) {
        if ((f.name==implicit_script_name)!=f.implicit_script || (f.implicit_script && f.entry_attribute) ||
            (f.name==cell_function_name && f.entry_attribute) ||
            (f.imported_entry && (!f.entry_attribute || f.implicit_script)))
            fail("invalid synthetic script identity",f.span);
        if (f.name.empty() || !functions.emplace(f.name, &f).second)
            fail("empty or duplicate function name: '" + f.name + "'", f.span);
        if (!f.borrowed_parameters.empty() && f.borrowed_parameters.size()!=f.parameters.size())
            fail("borrowed parameter metadata must match parameter count",f.span);
        if (!f.take_parameters.empty() && f.take_parameters.size()!=f.parameters.size())
            fail("take parameter metadata must match parameter count",f.span);
        if (!f.inout_parameters.empty() && f.inout_parameters.size()!=f.parameters.size())
            fail("inout parameter metadata must match parameter count",f.span);
        if (!f.share_parameters.empty() && f.share_parameters.size()!=f.parameters.size())
            fail("share parameter metadata must match parameter count",f.span);
        if (f.capture_count>f.parameters.size()) fail("invalid hidden capture count",f.span);
        std::size_t writes=0;
        for (std::size_t i=0;i<f.parameters.size();++i) {
            if (f.borrowed(i) && f.takes(i)) fail("take parameter cannot be borrowed",f.span);
            if (i>=f.visible_parameter_count() && (f.parameter_mode(i)!=ParameterMode::Borrow || f.parameters[i].type.contains_result()))
                fail("closure capture must be a result-free immutable borrowed parameter",f.span);
            if (!f.share_parameters.empty() && f.share_parameters[i] && (f.borrowed(i) || f.takes(i) || !f.parameters[i].type.is_shared()))
                fail("share parameter requires an owned Shared value",f.span);
            if (!f.inout_parameters.empty() && f.inout_parameters[i]) {
                if (f.takes(i) || f.borrowed(i)==owned_inout(ParameterMode::Inout,f.parameters[i].type))
                    fail("inout parameter has inconsistent ownership ABI",f.span);
                ++writes;
            }
        }
        if (writes) {
            if (!f.result.is_tuple() || f.result.elements.size()!=writes+1)
                fail("inout ABI result must carry declared result and writeback slots",f.span);
            std::size_t position=1;
            for (std::size_t i=0;i<f.parameters.size();++i) if (f.inout_parameters[i])
                expect(f.result.elements[position++],f.parameters[i].type,f.span);
        }
        verify_type(f.result,f.span);
        if (f.declared_result().contains_reader() && (!f.declared_result().returns_reader() || f.entry_attribute || f.implicit_script))
            fail("a reader must be returned directly, in Some or in Ok",f.span);
        if (f.declared_result().is_reader_wrapper() && f.declared_result().is_result() &&
            f.declared_result().type_arguments[1].contains_reader())
            fail("a reader cannot be returned as an error",f.span);
        for (std::size_t i=0;i<f.parameters.size();++i) {
            const auto& type=f.parameters[i].type;
            verify_type(type,f.span);
            if (type.contains_reader() && (!type.is_reader() || f.parameter_mode(i)!=ParameterMode::Inout))
                fail("reader requires a direct inout parameter",f.span);
        }
        if (f.capture_count) check_type(Type::shared(f.capture_type()),limits,f.span);
    }
    for (auto& f : module.functions) {
        if (f.blocks.empty() || !f.blocks[0].parameters.empty())
            fail("function needs an entry block without block parameters", f.span);
        std::vector<const Instruction*> appends,casts;
        Types global,entry_locals;
        std::unordered_set<Reg> ids;
        std::unordered_set<Reg> owned_inputs,none;
        for (std::size_t i=0;i<f.parameters.size();++i) {
            const auto& p=f.parameters[i];
            if (f.entry_local(i)) define(entry_locals,ids,p,f.span);
            else {
                define(global,ids,p,f.span);
                if (!f.borrowed(i)) owned_inputs.insert(p.id);
            }
        }
        for (auto& block : f.blocks) {
            bool terminal=block.exit.kind==ExitKind::Return || block.exit.kind==ExitKind::MatchFailure;
            const auto& allowed_inputs=terminal?owned_inputs:none;
            // Only a block that actually transfers a global needs a
            // private visible-global table; all other blocks refer to the
            // ordinary parameter table.
            std::optional<Types> remaining_globals;
            Types scope;
            if (!entry_locals.empty()) {
                for (const auto& edge:block.exit.edges)
                    if (edge.target==0) fail("cannot re-enter a block owning inout inputs",block.exit.span);
                if (&block==&f.blocks.front()) scope=entry_locals;
            }
            for (const auto& p : block.parameters) {
                verify_type(p.type,f.span);
                define(scope, ids, p, f.span);
            }
            for (const auto& inst : block.instructions) {
                verify_type(inst.result.type,inst.span);
                instruction(inst, remaining_globals?*remaining_globals:global, scope, functions,limits,allowed_inputs,casts);
                if (inst.op==Op::ListAppend && !inst.transferred.empty()) appends.push_back(&inst);
                for (auto position:inst.transferred) {
                    auto reg=inst.operands[position];
                    if (!scope.erase(reg)) {
                        if (!remaining_globals) remaining_globals=global;
                        remaining_globals->erase(reg);
                    }
                }
                define(scope, ids, inst.result, inst.span);
            }
            terminator(block.exit, f, remaining_globals?*remaining_globals:global, scope);
            schedule_releases(block,scope);
        }
        verify_bit_bounds(f,casts);
        // Stack nodes are identified by their unique begin register.
        // Every reachable join must have exactly the same active readers.
        auto factory=[&](const Instruction& i) {
            return i.op==Op::Call && functions.at(i.callee)->declared_result().returns_reader();
        };
        if (f.declared_result().returns_reader() || std::any_of(f.blocks.begin(),f.blocks.end(),[&](const auto& block) {
            return std::any_of(block.instructions.begin(),block.instructions.end(),[&](const auto& i){return is_stream(i.op) || factory(i);});
        })) {
            std::vector<std::optional<Reg>> tops(f.blocks.size());
            std::unordered_map<Reg,std::optional<Reg>> parent;
            std::unordered_map<Reg,unsigned> stream_mode;
            std::unordered_set<Reg> bound;
            auto reader_work=limits.effect_work;
            std::vector<bool> visited(f.blocks.size());visited[0]=true;
            std::vector<BlockId> pending{0};
            while (!pending.empty()) {
                auto id=pending.back();pending.pop_back();
                auto top=tops[id];
                const auto& block=f.blocks[id];
                // Bind in the opening block so a sibling path cannot claim
                // a binding it never executed.
                std::unordered_set<Reg> opened_here;
                std::optional<Reg> handoff;
                const Instruction* conditional=nullptr;
                std::optional<Reg> subject;
                for (const auto& i:block.instructions) {
                    if (handoff && i.op!=Op::Tuple && i.op!=Op::MakeVariant)
                        fail("reader handoff must immediately precede return",i.span);
                    if (conditional) {
                        if (is_stream(i.op) || i.op==Op::Call || i.op==Op::CallIndirect)
                            fail("test the reader factory result before other calls",i.span);
                        if (!subject && i.op==Op::Project && i.operands.front()==conditional->result.id && i.index==0)
                            subject=i.result.id;
                    }
                    if (factory(i)) {
                        if (functions.at(i.callee)->declared_result().is_reader_wrapper()) {
                            conditional=&i;
                            if (!i.result.type.is_tuple()) subject=i.result.id;
                            continue;
                        }
                        parent.emplace(i.result.id,top);
                        top=i.result.id;
                        bound.insert(*top);
                        stream_mode[*top]=functions.at(i.callee)->declared_result().type_arguments[0].is_text()?1:0;
                    }
                    else if (opens_stream(i.op)) {
                        parent.emplace(i.result.id,top);
                        top=i.result.id;
                        opened_here.insert(*top);
                    }
                    else if (i.op==Op::ReaderNext) continue; // may belong to a caller
                    else if (is_stream(i.op)) {
                        if (!top) fail("file reader outside its scope",i.span);
                        if (i.op==Op::StreamEnd) top=parent.at(*top);
                        else if (i.op==Op::StreamEndParent) {
                            auto outer=parent.at(*top);
                            if (!f.declared_result().returns_reader() || !outer || !bound.contains(*top))
                                fail("retaining a reader requires a bound child and a local parent",i.span);
                            // A sibling branch may still need the old parent chain.
                            // Give this shorter stack a distinct immutable identity.
                            parent.emplace(i.result.id,parent.at(*outer));
                            stream_mode.emplace(i.result.id,stream_mode.at(*top));
                            bound.insert(i.result.id);
                            top=i.result.id;
                        }
                        else if (i.op==Op::StreamBind) {
                            if (*i.index>=SYNTREL_HANDOFF_BYTES) {
                                if (!f.declared_result().returns_reader() || parent.at(*top) || !bound.contains(*top) ||
                                    (stream_mode.at(*top)==0)!=(*i.index==SYNTREL_HANDOFF_BYTES))
                                    fail("reader handoff requires one local bound reader of the declared kind",i.span);
                                handoff=i.result.id;
                            } else {
                                if (!opened_here.contains(*top) || !stream_mode.emplace(*top,*i.index).second)
                                    fail("reader must be bound once before the first read",i.span);
                                bound.insert(*top);
                            }
                        } else {
                            auto target=top;
                            auto distance=i.index.value_or(0);
                            if (distance>parent.size()) fail("reader outside current function",i.span);
                            if (distance>reader_work) throw Diagnostic("E_LIMIT","reader verification budget exceeded",i.span);
                            reader_work-=distance;
                            for (std::uint32_t n=0;n<distance;++n) {
                                target=parent.at(*target);
                                if (!target) fail("reader outside current function",i.span);
                            }
                            bool text=i.result.type.type_arguments[0].type_arguments[0].is_text();
                            unsigned mode=i.op==Op::StreamLineNext?2u:unsigned(text);
                            if (stream_mode.emplace(*target,mode).first->second!=mode)
                                fail("cannot mix byte and text reads in one file stream",i.span);
                        }
                    }
                }
                if (handoff && block.exit.kind!=ExitKind::Return) fail("reader handoff outside return",block.exit.span);
                const auto& declared=f.declared_result();
                if (block.exit.kind==ExitKind::Return) {
                    if (declared.returns_reader()) {
                        auto result=*block.exit.value;
                        auto n=block.instructions.size();
                        if (f.result.is_tuple()) {
                            if (!n) fail("missing reader return tuple",block.exit.span);
                            const auto& tuple=block.instructions[--n];
                            if (tuple.op!=Op::Tuple || tuple.result.id!=result || tuple.operands.empty())
                                fail("missing inout tuple for reader handoff",block.exit.span);
                            result=tuple.operands.front();
                        }
                        bool success=true;
                        if (declared.is_reader_wrapper()) {
                            if (!n) fail("missing reader outcome",block.exit.span);
                            const auto& tag=block.instructions[--n];
                            if (tag.op!=Op::MakeVariant || tag.result.id!=result)
                                fail("reader outcome must have a known tag at return",block.exit.span);
                            success=tag.index==declared.reader_tag();
                            if (success) result=tag.operands.at(0);
                        }
                        if (success) {
                            if (!handoff || result!=*handoff) fail("return must transfer the owned reader",block.exit.span);
                        } else if (top || handoff) fail("reader still open on failure",block.exit.span);
                    } else if (top) fail("return with an open file reader",block.exit.span);
                }
                std::optional<std::size_t> success_edge;
                if (conditional) {
                    const auto& test=block.instructions.back();
                    if (!subject || block.exit.kind!=ExitKind::Branch || test.op!=Op::IsVariant ||
                        test.operands.front()!=*subject || block.exit.value!=test.result.id)
                        fail("conditional reader requires a branch on its result tag",block.exit.span);
                    const auto& type=functions.at(conditional->callee)->declared_result();
                    success_edge=test.index==type.reader_tag()?0:1;
                    auto node=conditional->result.id;
                    parent.emplace(node,top);
                    bound.insert(node);
                    stream_mode[node]=type.type_arguments[0].type_arguments[0].is_text()?1:0;
                }
                for (std::size_t n=0;n<block.exit.edges.size();++n) {
                    const auto& edge=block.exit.edges[n];
                    auto next=top;
                    if (success_edge==n) next=conditional->result.id;
                    if (visited[edge.target]) {
                        if (tops[edge.target]!=next) fail("inconsistent file reader scopes",block.exit.span);
                    } else {visited[edge.target]=true;tops[edge.target]=next;pending.push_back(edge.target);}
                }
            }
        }
        if (!appends.empty()) {
            auto exclusive=detail::exclusive_lists(f);
            for (auto* i:appends) if (!exclusive.contains(i->operands.front()))
                fail("list append transfer requires exclusive storage",i->span);
        }
    }
    const Function* entry=nullptr;
    std::map<std::string_view,const Span*> dependency_entries;
    for (const auto& f:module.functions) if (f.entry_attribute || f.implicit_script) {
        const auto& site=f.implicit_script?f.span:*f.entry_attribute;
        if (f.imported_entry) {
            auto [first,inserted]=dependency_entries.emplace(f.span.file,&site);
            if (!inserted) throw Diagnostic("E_ENTRY","multiple entry functions",site,{{"previous entry",*first->second}});
        } else {
            if (entry) throw Diagnostic("E_ENTRY","multiple entry functions",site,
                {{"previous entry",entry->implicit_script?entry->span:*entry->entry_attribute}});
            entry=&f;
        }
        if (f.capture_count || f.parameters.size()>1 || (!f.parameters.empty() &&
            (f.parameters[0].type!=Type::list(Type::text()) || f.parameter_mode(0)!=ParameterMode::Value)))
            throw Diagnostic("E_ENTRY","entry takes no arguments or one value of type List[Text]",site);
        auto success=f.result.is_result()?f.result.type_arguments[0]:f.result;
        if (f.implicit_script && (!f.parameters.empty() || success!=Type::unit()))
            throw Diagnostic("E_ENTRY","implicit script must return Unit or Result[Unit,E] with no parameters",site);
        if (success!=Type::unit() && success!=Type::distinct("ExitStatus",Type::natural(8)))
            throw Diagnostic("E_ENTRY","@entry result must be Unit, ExitStatus or Result of either",site);
        check_entry_identity(f);
    }
    // A closure may be created and consumed inside one worker. Neither
    // callbacks nor shared identities may cross its ownership boundary.
    std::unordered_set<const Function*> checked;
    std::vector<const Function*> pending;
    auto visit=[&](const std::string& name) {
        auto* target=functions.at(name);
        if (checked.insert(target).second) pending.push_back(target);
    };
    for (const auto& f:module.functions) for (const auto& block:f.blocks)
        for (const auto& inst:block.instructions) for (const auto& name:inst.task_callees) {
            auto& target=*functions.at(name);
            auto check=[&](const Type& type) {
                if (type.contains_shared() || type.contains_callable())
                    throw Diagnostic("E_TASK","task '"+name+"' cannot transfer shared identities or callbacks; found "+type.str(),inst.span);
            };
            check(target.result);
            for (const auto& p:target.parameters) check(p.type);
            visit(name);
        }
    while (!pending.empty()) {
        auto& f=*pending.back();pending.pop_back();
        for (const auto& b:f.blocks) for (const auto& inst:b.instructions) {
            if (inst.op==Op::Call || inst.op==Op::FunctionRef || inst.op==Op::ClosureCreate) visit(inst.callee);
            if (is_virt_io(inst.op))
                throw Diagnostic("E_TASK","task functions cannot perform board I/O",inst.span);
            if (inst.op==Op::Tcp)
                throw Diagnostic("E_TASK","task functions cannot use blocking TCP",inst.span);
            if (is_file_write(inst.op) || is_console_write(inst.op) ||
                inst.op==Op::Child || inst.op==Op::ProcessCapture || inst.op==Op::ProcessPipeline)
                throw Diagnostic("E_TASK","task function '"+f.name+"' may read files but cannot write, print or launch processes",inst.span);
        }
    }
    verify_effects(module,limits.effect_work);
    for (const auto& f:module.functions)
        if (checked.contains(&f) && (f.published_effects()&(effect_suspend|effect_identity)))
            throw Diagnostic("E_TASK","task function '"+f.name+"' cannot suspend or create shared identities",f.span);
    return VerifiedModule(std::move(module));
}
const Function& VerifiedModule::entrypoint() const {
    for (const auto& f:module_.functions) if ((f.entry_attribute || f.implicit_script) && !f.imported_entry) return f;
    throw Diagnostic("E_ENTRY","module has no @entry function or executable script");
}
VerifiedModule VerifiedModule::with_source_names(const std::function<std::string(const std::string&)>& rename) && {
    auto qualify=[&](Span& site) {
        if (!site.file.empty()) site.file=rename(site.file);
    };
    for (auto& fn:module_.functions) detail::visit_sites(fn,qualify);
    for (auto& effect:module_.effect_requirements) qualify(effect.span);
    return std::move(*this);
}

const Function& VerifiedModule::function(std::string_view name) const {
    for (const auto& f : module_.functions)
        if (f.name == name) return f;
    throw Diagnostic("E_FUNCTION", "unknown function '" + std::string(name) + "'");
}
} // namespace lang
