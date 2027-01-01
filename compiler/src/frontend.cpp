#include "compiler_stack.hpp"
#include "binary_header.hpp"
#include "lang/frontend.hpp"
#include "lang/numeric.hpp"
#include "lang/utf8.hpp"
#include <algorithm>
#include <unordered_set>

namespace lang::frontend {
namespace {
enum class Kind {
    Name, Number, FloatNumber, Text, Bytes, Char, FormatStart, FormatText, FieldStart, FieldEnd, FormatEnd,
    Symbol, Newline, Indent, Dedent, End, Pending
};
struct IncompleteInput {};
struct OpenLiteral { std::size_t begin; };
struct Token {
    Kind kind;
    bool wraps_group{},pending_group{},lambda_group{};
    std::string_view text;
    std::size_t begin,end;
    Token(Kind k,std::string_view value,std::size_t from,std::size_t to)
        :kind(k),text(value),begin(from),end(to) {}
};
bool ascii_name_start(char c) { return (c>='a'&&c<='z') || (c>='A'&&c<='Z') || c=='_'; }
bool digit(char c) { return c>='0'&&c<='9'; }
bool ascii_name(char c) { return ascii_name_start(c)||digit(c); }
const std::unordered_set<std::string_view> reserved{
    "val","var","function","return","if","elif","else","while","for","in","break","continue","pass",
    "match","case","do","with","defer","unsafe","ignore","assert","struct","enum","type","distinct","record",
    "interface","extends","impl","extend","dyn","public","package","module","private","import","from","as",
    "init","deinit","borrow","inout","take","share","requires","ensures","effects","captures","invariant",
    "where","comptime","lazy","and","or","not","true","false","_"
};
const std::unordered_set<std::string_view> builtin_types{
    "Int","UInt","Bool","Unit","Wrapping","Saturating","Text","Bytes","Float","Char","Option","Result","ConversionError","ConstructionError","EncodingError","SequenceError","ConsoleError","IntegerParseError","FloatParseError","FileError","ProcessError","ProcessOutput","ProcessStatus","ProcessPipelineOutput","ProcessPipelineError",
    "List","Array","Overflowing","Shared","ExitStatus"
};
// Consume a complete escape, including its delimiters, before interpreting
// any later source character as part of the surrounding literal grammar.
template<class Error>
std::uint32_t decode_escape(std::string_view text,std::size_t& pos,std::size_t end,bool bytes,Error error) {
    auto slash=pos++;
    if (pos>=end || text[pos]=='\n' || text[pos]=='\r')
        error("unterminated literal escape",slash,pos);
    auto hex=[](char c)->int {
        if (c>='0' && c<='9') return c-'0';
        if (c>='a' && c<='f') return c-'a'+10;
        if (c>='A' && c<='F') return c-'A'+10;
        return -1;
    };
    char c=text[pos++];
    switch (c) {
    case '\\': case '"': case '\'': return static_cast<unsigned char>(c);
    case 'n': return '\n';
    case 'r': return '\r';
    case 't': return '\t';
    case '0':
        if (pos<end && digit(text[pos])) error("short NUL escape cannot be followed by a digit",pos,pos+1);
        return 0;
    case 'x': {
        if (end-pos<2 || hex(text[pos])<0 || hex(text[pos+1])<0)
            error("hex escape requires two digits",slash,pos);
        auto value=static_cast<std::uint32_t>(hex(text[pos])*16+hex(text[pos+1]));
        pos+=2;
        return value;
    }
    case 'u': {
        if (bytes) error("Unicode escapes are not permitted in Bytes",slash,pos);
        if (pos>=end || text[pos++]!='{') error("Unicode escape requires braces",slash,pos);
        std::uint32_t value=0;
        unsigned digits=0;
        while (pos<end && text[pos]!='}') {
            auto d=hex(text[pos]);
            if (d<0 || ++digits>6) error("invalid Unicode escape",pos,pos+1);
            value=value*16+static_cast<unsigned>(d);
            ++pos;
        }
        if (!digits || pos>=end) error("unterminated Unicode escape",slash,pos);
        ++pos;
        if (!utf8::scalar(value)) error("invalid Unicode scalar in Text escape",slash,pos);
        return value;
    }
    default:
        error("unknown literal escape",slash,pos);
        return 0; // The diagnostic callback always throws.
    }
}
bool continues_expression(const Token& token);
bool can_end_operand(const Token& token) {
    if (token.kind==Kind::Name)
        return !reserved.contains(token.text) || token.text=="true" || token.text=="false";
    if (token.kind==Kind::Symbol)
        return token.text==")" || token.text=="]" || token.text=="}" || token.text=="?";
    return token.kind==Kind::Number || token.kind==Kind::FloatNumber || token.kind==Kind::Text ||
           token.kind==Kind::Bytes || token.kind==Kind::Char || token.kind==Kind::FormatEnd;
}
class Lexer {
    compiler_stack::Guard stack_;
    std::string_view source_;
    const std::string& file_;
    Limits limits_;
    std::vector<Token> tokens_;
    std::vector<std::size_t> groups_;
    std::size_t last_open_{};
    std::size_t pos_{},indent_{},format_depth_{};
    bool start_{true},logical_{},interactive_{};
    [[noreturn]] void fail(std::string code,std::string message,std::size_t begin,std::size_t end,
                           std::vector<RelatedSpan> related={}) const {
        throw Diagnostic(std::move(code),std::move(message),{file_,begin,end},std::move(related));
    }
    void emit(Kind kind,std::size_t begin,std::size_t end) {
        if (tokens_.size()>=limits_.tokens) fail("E_LIMIT","source token budget exhausted",begin,end);
        if (kind==Kind::Pending && interactive_ && limits_.iterative_groups)
            for (auto index:groups_)
                if (tokens_[index].text=="(") tokens_[index].pending_group=true;
        tokens_.push_back({kind,source_.substr(begin,end-begin),begin,end});
    }
    void newline() {
        auto begin=pos_;
        if (source_[pos_]=='\r') {
            if (pos_+1==source_.size() || source_[pos_+1]!='\n')
                fail("E_SYNTAX","lone carriage return is not a source newline",pos_,pos_+1);
            ++pos_;
        }
        ++pos_;
        if (groups_.empty() && logical_ && !continues_expression(tokens_.back())) {
            emit(Kind::Newline,begin,pos_);
            logical_=false;
        }
        start_=true;
    }
    void layout() {
        auto begin=pos_;
        while (pos_<source_.size() && source_[pos_]==' ') ++pos_;
        if (pos_==source_.size() || source_[pos_]=='#' || source_[pos_]=='\n' || source_[pos_]=='\r') return;
        start_=false;
        if (!groups_.empty()) return;
        auto spaces=pos_-begin;
        // A continuation never changes the enclosing suite's indentation.
        // Blank lines and comments have already been skipped.
        if (logical_) {
            if (spaces<=indent_)
                fail("E_SYNTAX","indent the continuation of the expression",begin,pos_+1);
            return;
        }
        // A leading member or pipeline stage can extend a completed operand.
        // Leave suite headers and a standalone bitwise | to the normal layout rules.
        const bool member=source_[pos_]=='.' && pos_+1<source_.size() && ascii_name_start(source_[pos_+1]);
        const bool pipe=source_.substr(pos_,2)=="|>";
        if (spaces>indent_ && (member || pipe) && tokens_.size()>=2 &&
            tokens_.back().kind==Kind::Newline && can_end_operand(tokens_[tokens_.size()-2])) {
            tokens_.pop_back();
            return;
        }
        if ((spaces%4)!=0 || spaces>indent_+4)
            fail("E_SYNTAX","block indentation must use steps of four ASCII spaces",begin,pos_);
        if (spaces>indent_) { emit(Kind::Indent,begin,pos_); indent_=spaces; }
        else while (spaces<indent_) { indent_-=4; emit(Kind::Dedent,pos_,pos_); }
    }
    void symbol(std::string_view text,std::size_t begin) {
        const auto end=pos_;
        if (text=="++" || text=="--") fail("E_SYNTAX","increment/decrement operators do not exist",begin,end);
        if (text=="(" || text=="[" || text=="{") {
            if (!limits_.iterative_groups && groups_.size()+format_depth_>=limits_.nesting) fail("E_LIMIT","delimiter nesting budget exhausted",begin,end);
            groups_.push_back(tokens_.size());
        } else if (text==")" || text=="]" || text=="}") {
            if (groups_.empty()) fail("E_SYNTAX","unmatched closing delimiter",begin,end);
            const auto opening=groups_.back();
            auto& opener=tokens_[opening];
            if ((text==")" && opener.text!="(") || (text=="]" && opener.text!="[") || (text=="}" && opener.text!="{"))
                fail("E_SYNTAX","mismatched closing delimiter",begin,end,{{"opened here",{file_,opener.begin,opener.end}}});
            // The previous closing parenthesis must match the opening
            // immediately inside this one. Adjacent opens alone are not
            // sufficient: ((a), b) and ((a) + b) need both parser levels.
            if (limits_.iterative_groups && text==")" && last_open_==opening+1 &&
                tokens_.back().kind==Kind::Symbol && tokens_.back().text==")")
                opener.wraps_group=true;
            last_open_=opening;
            groups_.pop_back();
        } else if (text=="=>" && !tokens_.empty() && tokens_.back().kind==Kind::Symbol && tokens_.back().text==")") {
            // Reuse the matching delimiter even for nested function types.
            tokens_[last_open_].lambda_group=true;
        }
        emit(Kind::Symbol,begin,end);
    }
    struct FieldContext {
        std::size_t opening,group_base;
        std::string_view outer_quote;
    };
    [[noreturn]] void unclosed_field(FieldContext field,std::size_t boundary,const char* label) const {
        std::vector<RelatedSpan> related{{label,{file_,boundary,std::min(source_.size(),boundary+1)}}};
        if (groups_.size()>field.group_base) {
            const auto& group=tokens_[groups_.back()];
            related.push_back({"unclosed inner delimiter",{file_,group.begin,group.end}});
        }
        fail("E_SYNTAX","unclosed interpolation field",field.opening,field.opening+1,std::move(related));
    }
    void field(std::size_t opening,std::string_view quote) {
        FieldContext context{opening,groups_.size(),quote};
        const auto group_base=context.group_base;
        while (pos_<source_.size()) {
            auto c=source_[pos_];
            if ((c=='\n' && pos_+1==source_.size()) || (c=='\r' && pos_+2==source_.size()))
                unclosed_field(context,pos_,"physical line ends here");
            if (c=='\n' || c=='\r' || c=='#')
                fail("E_SYNTAX","interpolation fields cannot contain a physical newline or comment",pos_,pos_+1,
                     {{"interpolation field opens here",{file_,opening,opening+1}}});
            if (c==' ') {++pos_;continue;}
            if (c=='\t') fail("E_SYNTAX","tabs are not allowed outside comments/literals",pos_,pos_+1);
            if (c=='}' && groups_.size()==group_base) {
                auto end=pos_++;
                emit(Kind::FieldEnd,end,pos_);
                return;
            }
            if ((c=='}' && tokens_[groups_.back()].text!="{") || ((c==')' || c==']') && groups_.size()==group_base)) {
                auto site=groups_.size()>group_base?tokens_[groups_.back()].begin:opening;
                fail("E_SYNTAX","mismatched delimiter in interpolation field",pos_,pos_+1,
                     {{"opened here",{file_,site,site+1}}});
            }
            scan_token(&context);
        }
        unclosed_field(context,pos_,"end of input");
    }
    void formatted(std::size_t begin,const FieldContext* owner) {
        stack_.check();
        if (++format_depth_+(limits_.iterative_groups?0:groups_.size())>limits_.nesting)
            fail("E_LIMIT","formatted literal nesting budget exhausted",begin,pos_+1);
        bool triple=source_.substr(pos_).starts_with("\"\"\"");
        auto quote=triple?std::string_view("\"\"\""):std::string_view("\"");
        pos_+=quote.size();
        emit(Kind::FormatStart,begin,pos_);
        auto fragment=pos_;
        while (pos_<source_.size()) {
            if (source_.substr(pos_).starts_with(quote)) {
                if (fragment<pos_) emit(Kind::FormatText,fragment,pos_);
                auto end=pos_;
                pos_+=quote.size();
                emit(Kind::FormatEnd,end,pos_);
                --format_depth_;
                return;
            }
            auto c=source_[pos_];
            if (owner && (c=='\n' || c=='\r'))
                fail("E_SYNTAX","physical newline in interpolation field",pos_,pos_+1,
                     {{"interpolation field opens here",{file_,owner->opening,owner->opening+1}}});
            if (!triple && (c=='\n' || c=='\r'))
                fail("E_SYNTAX","physical newline in ordinary literal",pos_,pos_+1);
            if (c=='\\') {
                (void)decode_escape(source_,pos_,source_.size(),false,[&](std::string message,std::size_t first,std::size_t last) {
                    fail("E_LITERAL",std::move(message),first,last);
                });
                continue;
            }
            if (c=='{' || c=='}') {
                if (pos_+1<source_.size() && source_[pos_+1]==c) {pos_+=2;continue;}
                if (c=='}') fail("E_SYNTAX","single '}' in formatted Text; write '}}' for a literal brace",pos_,pos_+1);
                if (fragment<pos_) emit(Kind::FormatText,fragment,pos_);
                auto opening=pos_++;
                emit(Kind::FieldStart,opening,pos_);
                field(opening,quote);
                fragment=pos_;
                continue;
            }
            ++pos_;
        }
        if (interactive_ && triple && !owner) throw OpenLiteral{pos_};
        fail("E_SYNTAX","unterminated formatted Text",pos_,pos_,{{"opened here",{file_,begin,begin+1}}});
    }
    void scan_token(const FieldContext* owner) {
        auto c=source_[pos_];
        auto begin=pos_++;
        bool prefixed=(c=='b' || c=='r' || c=='f') && pos_<source_.size() && source_[pos_]=='"';
        if (c=='"' || c=='\'' || prefixed) {
            if (prefixed && c=='f') { formatted(begin,owner);return; }
            bool raw=prefixed && c=='r', bytes=prefixed && c=='b',character=c=='\'';

            auto opening=prefixed?pos_:begin;
            bool triple=!character && source_.substr(opening).starts_with("\"\"\"");
            if (triple && bytes) fail("E_LITERAL","triple Bytes literals are not permitted",begin,opening+3);
            auto quote=character?std::string_view("'"):triple?std::string_view("\"\"\""):std::string_view("\"");
            pos_=opening+quote.size();
            bool closed=false;
            while (pos_<source_.size()) {
                if (source_.substr(pos_).starts_with(quote)) {pos_+=quote.size();closed=true;break;}
                char next=source_[pos_++];
                if (owner && (next=='\n' || next=='\r')) {
                    if (quote==owner->outer_quote && pos_-1==opening+quote.size())
                        unclosed_field(*owner,opening,"quote encountered here");
                    fail("E_SYNTAX","physical newline in interpolation field",pos_-1,pos_,
                         {{"interpolation field opens here",{file_,owner->opening,owner->opening+1}},
                          {"literal opens here",{file_,opening,opening+quote.size()}}});
                }
                if (!triple && (next=='\n' || next=='\r'))
                    fail("E_SYNTAX","physical newline in ordinary literal",pos_-1,pos_);
                if (!raw && next=='\\') {
                    if (owner || (interactive_ && triple)) {
                        --pos_;
                        (void)decode_escape(source_,pos_,source_.size(),bytes,[&](std::string message,std::size_t first,std::size_t last) {
                            fail("E_LITERAL",std::move(message),first,last);
                        });
                    } else {
                        if (pos_==source_.size() || source_[pos_]=='\n' || source_[pos_]=='\r')
                            fail("E_LITERAL","unterminated literal escape",begin,pos_);
                        ++pos_;
                    }
                }
            }
            if (!closed) {
                if (owner && quote==owner->outer_quote)
                    unclosed_field(*owner,opening,"quote encountered here");
                if (interactive_ && triple && !owner) throw OpenLiteral{begin};
                fail("E_SYNTAX","unterminated string literal",begin,pos_);
            }
            emit(character?Kind::Char:bytes?Kind::Bytes:Kind::Text,begin,pos_);
        } else if (ascii_name_start(c)) {
            while (pos_<source_.size() && ascii_name(source_[pos_])) ++pos_;
            emit(Kind::Name,begin,pos_);
        } else if (digit(c)) {
            bool floating=false;
            const bool prefixed=c=='0' && pos_<source_.size() &&
                std::string_view("xXoObB").find(source_[pos_])!=std::string_view::npos;
            if (!prefixed) {
                auto digits=[&] {
                    while (pos_<source_.size() && (digit(source_[pos_]) || source_[pos_]=='_')) ++pos_;
                };
                digits();
                auto fraction_point=[&] {
                    if (pos_==source_.size() || source_[pos_]!='.') return false;
                    if (pos_+1==source_.size()) return true;
                    auto following=source_[pos_+1];
                    if (following=='e' || following=='E')
                        return pos_+2==source_.size() || !ascii_name_start(source_[pos_+2]);
                    return !ascii_name_start(following) || following=='_';
                };
                if (fraction_point()) {
                    floating=true;
                    ++pos_;
                    digits();
                }
                if (pos_<source_.size() && (source_[pos_]=='e' || source_[pos_]=='E')) {
                    floating=true;
                    ++pos_;
                    if (pos_<source_.size() && (source_[pos_]=='+' || source_[pos_]=='-')) ++pos_;
                    digits();
                }
                // A second numeric point stays part of the erroneous token.
                if (floating && fraction_point()) {
                    ++pos_;
                    digits();
                }
            }
            while (pos_<source_.size() && ascii_name(source_[pos_])) ++pos_;
            if (prefixed && pos_+1<source_.size() && source_[pos_]=='.' && digit(source_[pos_+1]))
                fail("E_LITERAL","non-decimal numeric literal cannot contain a decimal point",begin,pos_+1);
            if (floating) numeric::validate_float_spelling(source_.substr(begin,pos_-begin),{file_,begin,pos_});
            else if (owner) numeric::validate_integer_spelling(source_.substr(begin,pos_-begin),{file_,begin,pos_});
            emit(floating?Kind::FloatNumber:Kind::Number,begin,pos_);
        } else if (c=='.' && pos_<source_.size() && digit(source_[pos_])) {
            fail("E_LITERAL","decimal fraction requires digits on both sides of the point",begin,pos_);
        } else if (static_cast<unsigned char>(c)>=128) {
            fail("E_UNSUPPORTED","Unicode identifiers require the complete frontend",begin,pos_);
        } else {
            // Longest token wins, including known but unsupported forms.
            constexpr std::string_view multi[]={"**=","//=","<<=",">>=","->","==","!=","<=",">=","+=","-=",
                "*=","%=","&=","|=","^=","/=","**","//","<<",">>","++","--","=>","|>","::"};
            bool matched=false;
            for (auto text : multi) if (source_.substr(begin).starts_with(text)) {
                pos_=begin+text.size(); symbol(text,begin); matched=true; break;
            }
            if (!matched) {
                if (std::string_view("()[]{},:.=+-*%&|^~<>/?@").find(c)==std::string_view::npos)
                    fail("E_UNSUPPORTED","token is not part of the executable subset",begin,pos_);
                symbol(source_.substr(begin,1),begin);
            }
        }
    }
public:
    Lexer(std::string_view source,const std::string& file,Limits limits,bool interactive=false)
        :source_(source),file_(file),limits_(limits),interactive_(interactive) {}
    std::vector<Token> run() {
        if (limits_.nesting>512) fail("E_LIMIT","frontend nesting budget exceeds implementation ceiling",0,0);
        if (source_.size()>limits_.source_bytes) fail("E_LIMIT","source byte budget exhausted",0,0);
        if (auto invalid=utf8::scan(source_).error) fail("E_LITERAL","source is not valid UTF-8",*invalid,*invalid+1);
        for (std::size_t i=0;i<source_.size();) {
            auto n=utf8::width(source_,i),c=utf8::decode_scalar(source_,i);
            if (utf8::forbidden_source_scalar(c)) fail("E_SYNTAX","forbidden physical source scalar; use an escape for data",i,i+n);
            if (c=='\r' && (i+1==source_.size() || source_[i+1]!='\n'))
                fail("E_SYNTAX","lone carriage return is not a source newline",i,i+1);
            i+=n;
        }
        while (pos_<source_.size()) {
            if (start_) layout();
            if (pos_==source_.size()) break;
            char c=source_[pos_];
            if (c=='\n' || c=='\r') { newline(); continue; }
            if (c==' ') { ++pos_; continue; }
            if (c=='#') { while (pos_<source_.size() && source_[pos_]!='\n' && source_[pos_]!='\r') ++pos_; continue; }
            if (c=='\t') fail("E_SYNTAX","tabs are not allowed outside comments/literals",pos_,pos_+1);
            logical_=true;
            start_=false;
            try {scan_token(nullptr);}
            catch (const OpenLiteral& literal) {
                emit(Kind::Pending,literal.begin,literal.begin);
                return std::move(tokens_);
            }
        }
        if (!groups_.empty()) {
            if (interactive_) {
                emit(Kind::Pending,pos_,pos_);
                return std::move(tokens_);
            }
            auto p=tokens_[groups_.back()];
            fail("E_SYNTAX","unclosed delimiter",pos_,pos_,{{"opened here",{file_,p.begin,p.end}}});
        }
        if (logical_ && interactive_ && continues_expression(tokens_.back())) {
            emit(Kind::Pending,pos_,pos_);
            return std::move(tokens_);
        }
        if (logical_) emit(Kind::Newline,pos_,pos_);
        while (indent_) { indent_-=4; emit(Kind::Dedent,pos_,pos_); }
        emit(Kind::End,pos_,pos_);
        return std::move(tokens_);
    }
};
std::vector<Token> lex(std::string_view source,const std::string& file,Limits limits,bool interactive=false) {
    return compiler_stack::run([&]{return Lexer(source,file,limits,interactive).run();});
}
using hir::Expr;
using hir::ExprKind;
using hir::Stmt;
using hir::StmtKind;
enum class Root { Atom, Arithmetic, Shift, AndBits, XorBits, OrBits, Compare, Logic, Cast, Group, Pipeline };
struct Parsed { Expr expression; Root root; std::size_t height{1}; };
struct Binary { int priority; ExprKind kind; Root root; };
std::optional<Binary> binary(std::string_view text) {
    if (text=="or") return Binary{1,ExprKind::Or,Root::Logic};
    if (text=="and") return Binary{2,ExprKind::And,Root::Logic};
    if (text=="==") return Binary{4,ExprKind::Equal,Root::Compare};
    if (text=="!=") return Binary{4,ExprKind::NotEqual,Root::Compare};
    if (text=="<") return Binary{4,ExprKind::Less,Root::Compare};
    if (text=="<=") return Binary{4,ExprKind::LessEqual,Root::Compare};
    if (text==">") return Binary{4,ExprKind::Greater,Root::Compare};
    if (text==">=") return Binary{4,ExprKind::GreaterEqual,Root::Compare};
    if (text=="|") return Binary{5,ExprKind::BitOr,Root::OrBits};
    if (text=="^") return Binary{6,ExprKind::BitXor,Root::XorBits};
    if (text=="&") return Binary{7,ExprKind::BitAnd,Root::AndBits};
    if (text=="<<") return Binary{8,ExprKind::Shl,Root::Shift};
    if (text==">>") return Binary{8,ExprKind::Shr,Root::Shift};
    if (text=="+") return Binary{9,ExprKind::Add,Root::Arithmetic};
    if (text=="-") return Binary{9,ExprKind::Sub,Root::Arithmetic};
    if (text=="**") return Binary{12,ExprKind::Power,Root::Arithmetic};
    if (text=="*") return Binary{10,ExprKind::Mul,Root::Arithmetic};
    if (text=="/") return Binary{10,ExprKind::FloatDiv,Root::Arithmetic};
    if (text=="//") return Binary{10,ExprKind::FloorDiv,Root::Arithmetic};
    if (text=="%") return Binary{10,ExprKind::Mod,Root::Arithmetic};
    return {};
}
bool bits_root(Root r) { return r==Root::Shift || r==Root::AndBits || r==Root::XorBits || r==Root::OrBits; }
bool grouping_required(Root outer,Root inner) {
    if (outer==Root::Compare && inner==Root::Compare) return true;
    if (bits_root(outer)) return inner==Root::Arithmetic || inner==Root::Compare || (bits_root(inner)&&outer!=inner);
    return (outer==Root::Arithmetic || outer==Root::Compare) && bits_root(inner);
}
std::optional<StmtKind> assignment(std::string_view s) {
    if (s=="=") return StmtKind::Assign;
    if (s=="+=") return StmtKind::AddAssign;
    if (s=="-=") return StmtKind::SubAssign;
    if (s=="**=") return StmtKind::PowerAssign;
    if (s=="*=") return StmtKind::MulAssign;
    if (s=="/=") return StmtKind::FloatDivAssign;
    if (s=="//=") return StmtKind::FloorDivAssign;
    if (s=="%=") return StmtKind::ModAssign;
    if (s=="&=") return StmtKind::BitAndAssign;
    if (s=="|=") return StmtKind::BitOrAssign;
    if (s=="^=") return StmtKind::BitXorAssign;
    if (s=="<<=") return StmtKind::ShlAssign;
    if (s==">>=") return StmtKind::ShrAssign;
    return {};
}
bool continues_expression(const Token& token) {
    if (token.kind!=Kind::Symbol && token.kind!=Kind::Name) return false;
    return token.text=="." || token.text=="|>" || token.text=="as" ||
           binary(token.text).has_value() || assignment(token.text).has_value();
}
class Parser {
    compiler_stack::Guard stack_;
    std::optional<Span> map_literal_;
    std::vector<hir::Constant> array_lengths_;
    const hir::StructureDefinition* generated_header_=nullptr;
    std::string file_;
    Limits limits_;
    std::vector<Token> tokens_;
    // Interactive only. Token intervals are recorded in parameter order,
    // with an exclusive end just past the lambda body.
    struct ParameterScope { std::size_t start,end; };
    std::vector<ParameterScope> lambda_scopes_;
    std::size_t pos_{},depth_{};
    std::size_t type_capacity_=compiler_stack::type_capacity();
    bool interactive_{};
    std::size_t expression_capacity() const {
        return limits_.iterative_groups && limits_.nesting==Limits{}.nesting
            ?std::max(limits_.nesting,type_capacity_):limits_.nesting;
    }
    enum class Tree { Statement, Type, Expression };
    struct Depth {
        Parser& p;
        explicit Depth(Parser& parser,Tree tree=Tree::Statement):p(parser) {
            p.stack_.check();
            const bool local_type=tree==Tree::Type && p.limits_.iterative_groups && p.limits_.nesting==Limits{}.nesting;
            const auto capacity=tree==Tree::Expression?p.expression_capacity():p.limits_.nesting;
            // Closing tokens on a later REPL line may collapse this whole
            // run into one group. Only defer an actually unmatched opener.
            const auto limit=local_type?p.type_capacity_:capacity;
            if (p.depth_>=std::min(limit,p.limits_.nesting) && p.peek().pending_group)
                throw IncompleteInput{};
            if (++p.depth_>limit) {
                if (tree==Tree::Expression && capacity>p.limits_.nesting)
                    p.fail("E_LIMIT","insufficient stack for nested expression operations",p.peek());
                if (local_type) p.fail("E_LIMIT","insufficient stack for recursive type operations",p.peek());
                p.fail("E_LIMIT","parser nesting budget exhausted",p.peek());
            }
        }
        ~Depth(){--p.depth_;}
    };
    const Token& peek(std::size_t offset=0) const { return tokens_[std::min(pos_+offset,tokens_.size()-1)]; }
    Span span(Token t) const { return {file_,t.begin,t.end}; }
    [[noreturn]] void fail(std::string code,std::string message,Token t) const {
        if (t.kind==Kind::Pending && code=="E_SYNTAX") throw IncompleteInput{};
        throw Diagnostic(std::move(code),std::move(message),span(t));
    }
    bool trailing_layout() const {
        auto i=pos_;
        while (i+1<tokens_.size() && tokens_[i].kind==Kind::Dedent) ++i;
        return tokens_[i].kind==Kind::End;
    }
    bool at(std::string_view text) const { return (peek().kind==Kind::Name || peek().kind==Kind::Symbol) && peek().text==text; }
    bool take(std::string_view text) { if (!at(text)) return false; ++pos_; return true; }
    Token get() { auto result=peek(); if (result.kind!=Kind::End && result.kind!=Kind::Pending) ++pos_; return result; }
    Token require(std::string_view text) {
        if (!at(text)) fail("E_SYNTAX","expected '"+std::string(text)+"'",peek());
        return get();
    }
    Token require(Kind kind,std::string message) {
        if (interactive_ && kind==Kind::Indent && trailing_layout()) throw IncompleteInput{};
        if (peek().kind!=kind) fail("E_SYNTAX",std::move(message),peek());
        return get();
    }
    Token name() {
        auto token=require(Kind::Name,"expected name");
        if (reserved.contains(token.text)) fail("E_SYNTAX","keyword cannot be used as a name",token);
        return token;
    }
    SourceName path(Token first) {
        SourceName result{std::string(first.text),span(first)};
        while (take(".")) {
            auto part=name();
            result.text+='.';
            result.text+=part.text;
            result.span.end=part.end;
        }
        return result;
    }
    void end_line() { require(Kind::Newline,"expected end of logical line"); }
    hir::BindingPattern binding_pattern() {
        Depth guard(*this);
        auto start=peek();
        if (take("_")) return {"_",{},span(start)};
        std::string constructor;
        if (!at("(")) {
            constructor=name().text;
            if (!at(".") && !at("(")) return {std::move(constructor),{},span(start)};
            while (take(".")) constructor+="."+std::string(name().text);
        }
        require("(");
        hir::BindingPattern out{{},{},span(start),std::move(constructor)};
        do {
            if (take("*")) {
                auto star=tokens_[pos_-1];
                if (out.constructor.empty()) fail("E_PATTERN","only struct bindings allow '*_'",star);
                out.rest=Span{file_,star.begin,require("_").end};
                (void)take(",");
                if (!at(")")) fail("E_PATTERN","'*_' must be last in a struct binding",peek());
                break;
            }
            if (!out.constructor.empty() && peek().kind==Kind::Name && peek(1).text=="=") {
                auto label=name();
                require("=");
                if (out.labels.empty()) {
                    out.labels.resize(out.elements.size());
                    for (const auto& child:out.elements) out.label_spans.push_back(child.span);
                }
                out.labels.emplace_back(label.text);
                out.label_spans.push_back(span(label));
            } else if (!out.labels.empty()) {
                fail("E_PATTERN","positional binding follows a named field",peek());
            }
            out.elements.push_back(binding_pattern());
            if (out.constructor.empty() && out.elements.size()==1) require(",");
            else if (!take(",")) break;
        } while (!at(")"));
        out.span.end=require(")").end;
        return out;
    }
    Type array_type_tail() {
        auto element=type();
        require(",");
        auto result=Type::array(std::move(element),0);
        auto ends=[&](std::size_t n){return peek(n).text=="]" || peek(n).text==",";};
        // Preserve the literal fast path and the existing module name
        // diagnostics. Only compound expressions need a private initializer.
        std::size_t parts=1;
        if (peek().kind==Kind::Name)
            while (peek(parts).text=="." && peek(parts+1).kind==Kind::Name) parts+=2;
        if (peek().kind==Kind::Number && ends(1)) {
            auto count=get();
            auto parsed=numeric::parse_integer(count.text,33,span(count));
            auto extent=parsed.bits.getLimitedValue();
            if (extent>UINT32_MAX) fail("E_LIMIT","Array length exceeds UInt32 representation",count);
            result.extent=static_cast<std::uint32_t>(extent);
        } else if (peek().kind==Kind::Name && !reserved.contains(peek().text) && ends(parts)) {
            result.nominal=path(name()).text;
        } else {
            auto start=peek();
            auto value=expression().expression;
            auto at=Span{file_,start.begin,tokens_[pos_-1].end};
            result.nominal="<Array length "+std::to_string(start.begin)+" in "+file_+">";
            array_lengths_.push_back({result.nominal,{},std::move(value),std::move(at)});
        }
        take(","); require("]");
        return result;
    }
    std::pair<EffectMask,Token> effect_bound() {
        require("[");
        EffectMask bound=0;
        std::map<EffectMask,Token> origins;
        if (!at("]")) do {
            auto token=name();
            auto bit=effect_named(token.text);
            if (!bit) fail("E_EFFECT","unknown effect '"+std::string(token.text)+"'",token);
            if (auto previous=origins.find(*bit);previous!=origins.end())
                throw Diagnostic("E_EFFECT","duplicate effect '"+std::string(token.text)+"'",span(token),{{"first effect listed here",span(previous->second)}});
            origins.emplace(*bit,token);bound|=*bit;
        } while (take(",") && !at("]"));
        return {bound,require("]")};
    }
    // Keep the outer pair (which may introduce a callable type) and
    // the innermost pair (possibly a tuple or unit). Only the intermediate
    // pairs are guaranteed to be redundant in both grammars.
    std::size_t skip_wrappers(Token outer) {
        const auto first=pos_;
        if (outer.wraps_group)
            while (peek().wraps_group) ++pos_;
        return pos_-first;
    }
    void close_wrappers(std::size_t count) {
        for (std::size_t i=0;i<count;++i) require(")");
    }
    // Only the compiler's binary-header template can refer to an existing
    // field by index. Preserve module identities and symbolic array extents.
    const auto& generated_field() {
        auto index=require(Kind::Number,"expected generated field index");
        auto i=numeric::parse_integer(index.text,64,span(index)).bits.getLimitedValue();
        return generated_header_->fields.at(i);
    }
    Type type() {
        Depth guard(*this,Tree::Type);
        if (generated_header_ && take("@")) return generated_field().type;
        if (take("(")) {
            auto start=tokens_[pos_-1];
            const auto wrappers=skip_wrappers(start);
            std::vector<Type> elements;
            std::vector<ParameterMode> modes;
            bool comma=false;
            if (!at(")")) do {
                if (elements.size()>=UINT32_MAX) fail("E_LIMIT","too many tuple/callable type elements",peek());
                auto mode=ParameterMode::Value;
                if (take("borrow")) mode=ParameterMode::Borrow;
                else if (take("inout")) mode=ParameterMode::Inout;
                else if (take("take")) mode=ParameterMode::Take;
                else if (take("share")) mode=ParameterMode::Share;
                modes.push_back(mode);elements.push_back(type());
                if (!take(",")) break;
                comma=true;
            } while (!at(")"));
            close_wrappers(wrappers);
            require(")");
            if (take("->")) {
                auto result=type();
                if (!take("effects"))
                    fail("E_INFER","functional type needs an explicit effect upper bound in this prototype; use effects [...] or effects []",peek());
                auto [bound,end]=effect_bound();(void)end;
                if (!(bound&effect_mutate) && std::find(modes.begin(),modes.end(),ParameterMode::Inout)!=modes.end())
                    fail("E_EFFECT","inout callable parameter requires mutate in its effect bound",start);
                return Type::callable(std::move(elements),std::move(result),std::move(modes),bound);
            }
            if (elements.empty()) fail("E_SYNTAX","empty parentheses in a type require a function arrow",start);
            if (std::any_of(modes.begin(),modes.end(),[](auto mode){return mode!=ParameterMode::Value;}))
                fail("E_TYPE","parameter modes require a callable type",start);
            if (elements.size()==1 && !comma) return std::move(elements[0]);
            return Type::tuple(std::move(elements));
        }
        if (take("record")) {
            require("(");
            std::vector<std::string> fields;
            std::vector<Type> types;
            std::map<std::string,Span> seen;
            do {
                auto field=name();
                auto [prev,added]=seen.emplace(std::string(field.text),span(field));
                if (!added) throw Diagnostic("E_NAME","duplicate record field '"+std::string(field.text)+"'",span(field),{{"previous field",prev->second}});
                if (fields.size()>=UINT32_MAX) fail("E_LIMIT","too many record type fields",field);
                require(":");
                fields.emplace_back(field.text); types.push_back(type());
            } while (take(",") && !at(")"));
            require(")");
            return Type::record(std::move(fields),std::move(types));
        }
        auto token=name();
        if (token.text=="Bool") return Type::boolean();
        if (token.text=="Unit") return Type::unit();
        if (token.text=="Text") return Type::text();
        if (token.text=="Bytes") return Type::bytes();
        if (token.text=="Char") return Type::character();
        if (token.text=="Array") {require("[");return array_type_tail();}
        if (token.text=="Shared") {require("[");auto element=type();require("]");return Type::shared(std::move(element));}
        if (token.text=="List") {require("[");auto element=type();require("]");return Type::list(std::move(element));}
        if (token.text=="Int" && !at("[")) return Type::big_integer();
        if (token.text=="Float" && take("[")) {
            auto width=require(Kind::Number,"expected Float width");
            auto parsed=numeric::parse_integer(width.text,32,span(width));
            const auto bits=parsed.bits.getLimitedValue(65);
            if (bits!=32 && bits!=64) fail("E_TYPE","supported Float widths are 32 and 64",width);
            require("]");
            return Type::floating(static_cast<unsigned>(bits));
        }
        if (token.text=="Int" || token.text=="UInt") {
            require("[");
            auto n=require(Kind::Number,"expected fixed integer width");
            auto parsed=numeric::parse_integer(n.text,32,span(n));
            auto width=parsed.bits.getLimitedValue(static_cast<std::uint64_t>(limits_.numeric.integer_bits)+1);
            if (!width || width>limits_.numeric.integer_bits)
                fail("E_LIMIT","fixed integer width outside implementation budget",n);
            require("]");
            return token.text=="Int"?Type::integer(static_cast<unsigned>(width)):Type::natural(static_cast<unsigned>(width));
        }
        if (token.text=="Wrapping" || token.text=="Saturating") {
            require("["); auto t=type(); require("]");
            if (!t.is_fixed_integer() || t.overflow!=OverflowPolicy::Checked)
                fail("E_TYPE","overflow policy requires an ordinary fixed integer",token);
            t.overflow=token.text=="Wrapping"?OverflowPolicy::Wrapping:OverflowPolicy::Saturating;
            return t;
        }
        if (builtin_types.contains(token.text) && token.text!="Option" && token.text!="Result" && token.text!="ConversionError" && token.text!="ConstructionError" && token.text!="EncodingError" && token.text!="SequenceError" && token.text!="ConsoleError" && token.text!="FileError" && token.text!="ProcessError" && token.text!="ProcessOutput" && token.text!="ProcessStatus" && token.text!="ProcessPipelineOutput" && token.text!="ProcessPipelineError" && token.text!="IntegerParseError" && token.text!="FloatParseError" && token.text!="ExitStatus")
            fail("E_UNSUPPORTED","type '"+std::string(token.text)+"' is not implemented in the current frontend",token);
        auto qualified=path(token);
        std::vector<Type> args;
        if (take("[")) {
            do { args.push_back(type()); } while (take(",") && !at("]"));
            require("]");
        }
        return Type::named(std::move(qualified.text),std::move(args));
    }
    std::size_t height(std::size_t child,Token site) const {
        if (child>=expression_capacity()) fail("E_LIMIT","expression tree depth budget exhausted",site);
        return child+1;
    }
    Parsed call(Token token,bool record,bool stage=false) {
        std::vector<Expr> args;
        std::vector<std::string> labels;
        std::vector<Span> sites;
        bool named=false;
        std::size_t deepest=0;
        if (!at(")")) {
            do {
                auto start=peek();
                std::string label;
                if (record || (peek().kind==Kind::Name && peek(1).text=="=")) {
                    auto id=name(); require("="); label=std::string(id.text); named=true;
                }
                auto mode=hir::ParameterMode::Value;
                if (take("borrow")) mode=hir::ParameterMode::Borrow;
                else if (take("inout")) mode=hir::ParameterMode::Inout;
                else if (take("take")) mode=hir::ParameterMode::Take;
                else if (take("share")) mode=hir::ParameterMode::Share;
                if (record && mode!=hir::ParameterMode::Value)
                    fail("E_ARGUMENT","ownership modifier is not valid on a record field",start);
                auto before=pos_;
                auto arg=expression();
                arg.expression.argument_mode=mode;
                if (mode!=hir::ParameterMode::Value) arg.expression.argument_mode_begin=tokens_[before-1].begin;
                if (stage && pos_==before+1 && tokens_[before].text=="it" && arg.expression.kind==ExprKind::Name) {
                    arg.expression.kind=ExprKind::PipeInput;arg.expression.name.clear();
                }
                deepest=std::max(deepest,arg.height);
                args.push_back(std::move(arg.expression)); labels.push_back(std::move(label)); sites.push_back(span(start));
            } while (take(",") && !at(")"));
        }
        auto end=require(")");
        if (record && args.empty()) fail("E_SYNTAX","record literal requires at least one field",token);
        Expr out{record?ExprKind::Record:ExprKind::Call,std::move(args),record?std::string{}:std::string(token.text),{},{file_,token.begin,end.end}};
        if (!record && token.kind==Kind::Name) out.callee_begin=token.begin;
        if (named) { out.labels=std::move(labels); out.label_spans=std::move(sites); }
        return {std::move(out),Root::Atom,height(deepest,token)};
    }
    Parsed lambda(bool grouped) {
        auto start=peek();
        const auto first_scope=lambda_scopes_.size();
        if (grouped) require("(");
        std::vector<hir::LambdaParameter> params;
        std::map<std::string,Span> seen;
        if (!grouped || !at(")")) do {
            auto token=at("_")?get():name();
            if (params.size()>=UINT32_MAX) fail("E_LIMIT","too many lambda parameters",token);
            if (token.text!="_") {
                auto [previous,added]=seen.emplace(std::string(token.text),span(token));
                if (!added) throw Diagnostic("E_NAME","duplicate lambda parameter '"+std::string(token.text)+"'",span(token),{{"first parameter",previous->second}});
            }
            if (interactive_ && token.text!="_") lambda_scopes_.push_back({pos_-1,0});
            params.push_back({std::string(token.text),span(token)});
            if (grouped && take(":")) params.back().annotation=type();
            if (!grouped || !take(",")) break;
        } while (!at(")"));
        if (grouped) require(")");
        require("=>");
        const auto own_end=lambda_scopes_.size();
        auto body=expression();
        for (auto i=first_scope;i<own_end;++i) lambda_scopes_[i].end=pos_;
        auto end=tokens_[pos_-1].end;
        Expr out{ExprKind::Lambda,{std::move(body.expression)},{},{},{file_,start.begin,end}};
        out.lambda_parameters=std::move(params);
        return {std::move(out),Root::Atom,height(body.height,start)};
    }
    Parsed format_literal() {
        auto start=get();
        std::vector<Expr> parts;
        std::size_t deepest=0,literal_bytes=0;
        while (peek().kind!=Kind::FormatEnd) {
            if (peek().kind==Kind::FormatText) {
                auto token=get();
                auto text=blob_literal(token);
                if (text.data.size()>limits_.numeric.blob_bytes-literal_bytes)
                    fail("E_LIMIT","formatted literal text exceeds byte budget",token);
                literal_bytes+=text.data.size();
                parts.push_back({ExprKind::Literal,{},{},std::move(text),span(token)});
            } else {
                auto opening=require(Kind::FieldStart,"expected interpolation field");
                if (peek().kind==Kind::FieldEnd) fail("E_SYNTAX","empty interpolation field",opening);
                auto value=expression();
                deepest=std::max(deepest,value.height);
                parts.push_back(std::move(value.expression));
                require(Kind::FieldEnd,"expected '}' after one interpolation expression");
            }
        }
        auto end=get();
        Span site{file_,start.begin,end.end};
        if (parts.empty()) return {{ExprKind::Literal,{},{},Value::blob(Type::text(),{}),site},Root::Atom};
        if (parts.size()==1 && !deepest) {
            parts.front().span=site;
            return {std::move(parts.front()),Root::Atom};
        }
        return {{ExprKind::TextJoin,std::move(parts),{},{},site},Root::Atom,height(std::max(deepest,std::size_t(1)),start)};
    }
    Parsed prefix(int min) {
        // The enclosing expression already accounts for this level.
        auto token=peek();
        if (min<=1 && ((token.kind==Kind::Name && (token.text=="_" || !reserved.contains(token.text)) && peek(1).text=="=>") || token.lambda_group))
            return lambda(at("("));
        if (generated_header_ && take("@")) {
            const auto& field=generated_field();
            const auto& type=field.type.is_array()?field.type:field.type.type_arguments.at(0);
            return {{ExprKind::ArrayLength,{},{},{},field.span,type},Root::Atom};
        }
        if (token.kind==Kind::FormatStart) return format_literal();
        if (token.kind==Kind::Text || token.kind==Kind::Bytes || token.kind==Kind::Char) {
            get();
            return {{ExprKind::Literal,{},{},blob_literal(token),span(token)},Root::Atom};
        }
        const bool logical=at("not");
        if (logical || at("-") || at("~") || at("+")) {
            if (logical && min>3) fail("E_SYNTAX","logical not needs grouping in this position",token);
            const auto first=pos_;
            do { get(); } while (limits_.iterative_groups &&
                (logical?at("not"):(at("-") || at("~") || at("+"))));
            const auto end=pos_;
            auto arg=expression(logical?3:12);
            const auto root=!logical && arg.root==Root::Arithmetic?Root::Arithmetic:Root::Atom;
            auto kind=[](Token op) {
                return op.text=="not"?ExprKind::Not:op.text=="-"?ExprKind::Neg:
                    op.text=="+"?ExprKind::Pos:ExprKind::BitNot;
            };
            Expr out{kind(token),{},{},{},span(token)};
            out.args.push_back(std::move(arg.expression));
            if (end-first>1) {
                out.kind=ExprKind::PrefixChain;
                out.steps.reserve(end-first);
                for (auto i=end;i>first;--i)
                    out.steps.push_back({kind(tokens_[i-1]),span(tokens_[i-1])});
            }
            return {std::move(out),root,height(arg.height,token)};
        }
        if (take("{")) {
            if (!map_literal_) map_literal_=span(token);
            std::vector<Expr> entries;
            std::map<std::pair<std::string,std::string>,Span> keys;
            std::size_t deepest=0;
            if (!at("}")) do {
                if (entries.size()/2>=limits_.numeric.list_elements) fail("E_LIMIT","Map literal exceeds element budget",peek());
                auto key=expression();
                require(":");
                if (auto& value=key.expression.literal) {
                    auto [first,unique]=keys.emplace(std::pair{value->type.str(),value->str()},key.expression.span);
                    if (!unique) throw Diagnostic("E_DUPLICATE_KEY","duplicate key in Map literal",key.expression.span,
                                                   {{"first occurrence",first->second}});
                }
                auto value=expression();
                deepest=std::max({deepest,key.height,value.height});
                entries.push_back(std::move(key.expression));
                entries.push_back(std::move(value.expression));
            } while (take(",") && !at("}"));
            auto end=require("}");
            return {{ExprKind::MapLiteral,std::move(entries),{},{},{file_,token.begin,end.end}},Root::Atom,height(deepest,token)};
        }
        if (take("[")) {
            std::vector<Expr> elements;std::size_t deepest=0;
            if (!at("]")) do {
                if (elements.size()>=limits_.numeric.list_elements) fail("E_LIMIT","List constructor exceeds element budget",peek());
                auto next=expression();deepest=std::max(deepest,next.height);
                elements.push_back(std::move(next.expression));
            } while (take(",") && !at("]"));
            auto end=require("]");
            return {{ExprKind::List,std::move(elements),{},{},{file_,token.begin,end.end}},Root::Atom,height(deepest,token)};
        }
        if (take("(")) {
            if (take(")")) return {{ExprKind::Literal,{},{},Value::unit(),{file_,token.begin,tokens_[pos_-1].end}},Root::Atom};
            const auto wrappers=skip_wrappers(token);
            auto inside=expression();
            close_wrappers(wrappers);
            if (take(",")) {
                std::vector<Expr> elements;
                auto deepest=inside.height;
                elements.push_back(std::move(inside.expression));
                while (!at(")")) {
                    if (elements.size()>=UINT32_MAX) fail("E_LIMIT","too many tuple elements",peek());
                    auto next=expression();
                    deepest=std::max(deepest,next.height);
                    elements.push_back(std::move(next.expression));
                    if (!take(",")) break;
                }
                auto end=require(")");
                return {{ExprKind::Tuple,std::move(elements),{},{},{file_,token.begin,end.end}},Root::Atom,height(deepest,token)};
            }
            require(")");
            inside.root=Root::Group;
            return inside;
        }
        if (token.kind==Kind::FloatNumber) {
            get();
            return {{ExprKind::FloatLiteral,{},std::string(token.text),{},span(token)},Root::Atom};
        }
        if (token.kind==Kind::Number) {
            get();
            return {{ExprKind::Literal,{},{},numeric::parse_integer(token.text,limits_.numeric.bigint_bits,span(token)),span(token)},Root::Atom};
        }
        if (take("true") || take("false"))
            return {{ExprKind::Literal,{},{},Value::boolean(token.text=="true"),span(token)},Root::Atom};
        if (take("record")) { require("("); return call(token,true); }
        if (at("inout") || at("borrow") || at("take") || at("share"))
            fail("E_UNSUPPORTED","explicit ownership modes are not implemented yet",peek());
        if (peek().kind!=Kind::Name || reserved.contains(peek().text))
            fail("E_SYNTAX","expected expression",peek());
        token=name();
        if (take("(")) {
            auto result=call(token,false);
            if (token.text=="Array") {result.expression.kind=ExprKind::Array;result.expression.name.clear();}
            return result;
        }
        return {{ExprKind::Name,{},std::string(token.text),{},span(token)},Root::Atom};
    }
    Parsed expression(int min=1) {
        Depth guard(*this,Tree::Expression);
        auto left=prefix(min);
        while (true) {
            if (min<=1 && take("|>")) {
                auto marker=tokens_[pos_-1];
                if (left.root==Root::Compare || left.root==Root::Logic)
                    fail("E_SYNTAX","parenthesize logical or comparison expression at the pipeline boundary",marker);
                if (at("(")) {
                    auto stage=prefix(1);
                    if (stage.root!=Root::Group || stage.expression.kind!=ExprKind::Lambda || stage.expression.lambda_parameters.size()!=1)
                        fail("E_SYNTAX","pipeline lambda stage must be a parenthesized unary lambda",marker);
                    if (take("?")) {
                        auto question=tokens_[pos_-1];
                        stage.expression={ExprKind::Propagate,{std::move(stage.expression)},{},{},span(question)};
                        stage.height=height(stage.height,question);
                    }
                    auto deep=height(std::max(left.height,stage.height),marker);
                    left={{ExprKind::Pipe,{std::move(left.expression),std::move(stage.expression)},{},{},span(marker)},Root::Pipeline,deep};
                    continue;
                }
                const auto mode_begin=peek().begin;
                auto mode=hir::ParameterMode::Value;
                if (take("borrow")) mode=hir::ParameterMode::Borrow;
                else if (take("inout")) mode=hir::ParameterMode::Inout;
                else if (take("take")) mode=hir::ParameterMode::Take;
                else if (take("share")) mode=hir::ParameterMode::Share;
                auto target=name();
                std::string path(target.text);
                auto member=target;
                std::uint64_t first_member=UINT64_MAX;
                while (take(".")) {
                    member=name();
                    if (first_member==UINT64_MAX) first_member=member.begin;
                    path+="."+std::string(member.text);
                }
                std::vector<Type> specialization;
                if (take("::")) {
                    auto spec=tokens_[pos_-1];
                    if (!at("[") || peek().begin!=spec.end) fail("E_SYNTAX","explicit specialization uses the indivisible ::[ token",spec);
                    get();
                    do { specialization.push_back(type()); } while (take(",") && !at("]"));
                    require("]");
                }
                Parsed stage{{ExprKind::Call,{},path,{},span(target)},Root::Atom};
                if (take("(")) {
                    stage=call({Kind::Name,path,target.begin,target.end},false,true);
                    auto holes=std::count_if(stage.expression.args.begin(),stage.expression.args.end(),[](const auto& arg){return arg.kind==ExprKind::PipeInput;});
                    if (holes!=1) fail("E_SYNTAX","pipeline call requires exactly one direct it argument; omit parentheses for a unary stage",target);
                } else stage.expression.args.push_back({ExprKind::PipeInput,{},{},{},span(target)});
                if (mode!=hir::ParameterMode::Value) {
                    for (auto& arg:stage.expression.args) if (arg.kind==ExprKind::PipeInput) {
                        if (arg.argument_mode!=hir::ParameterMode::Value)
                            fail("E_ARGUMENT","pipeline input mode specified twice",target);
                        arg.argument_mode=mode;
                        arg.argument_mode_begin=mode_begin;
                    }
                }
                stage.expression.callee_begin=member.begin;
                stage.expression.module_member_begin=first_member;
                stage.expression.specialization=std::move(specialization);
                if (take("?")) {
                    auto question=tokens_[pos_-1];
                    stage.expression={ExprKind::Propagate,{std::move(stage.expression)},{},{},span(question)};
                    stage.height=height(stage.height,question);
                }
                auto deep=height(std::max(left.height,stage.height),marker);
                left={{ExprKind::Pipe,{std::move(left.expression),std::move(stage.expression)},{},{},span(marker)},Root::Pipeline,deep};
                continue;
            }
            if (left.root==Root::Pipeline) break; // group before a different postfix/operator
            if (take("?")) {
                // Continue on the success value exactly as for (expression?).
                // Keep one propagation node and diagnostic span per marker.
                auto marker=tokens_[pos_-1];
                if (left.expression.kind==ExprKind::Propagate) {
                    const auto kind=peek().kind;
                    if (kind==Kind::Number || kind==Kind::FloatNumber || kind==Kind::Text ||
                        kind==Kind::Bytes || kind==Kind::Char || kind==Kind::FormatStart ||
                        (kind==Kind::Name && (!reserved.contains(peek().text) || at("true") || at("false"))))
                        fail("E_SYNTAX","two ? operators propagate twice. For a fallback use item.value_or(value). For lazy evaluation use "
                             "option.value_or_else(() => value) or result.recover(_ => value)",marker);
                }
                auto deep=height(left.height,marker);
                std::vector<Expr> args; args.push_back(std::move(left.expression));
                left={{ExprKind::Propagate,std::move(args),{},{},span(marker)},Root::Atom,deep};
                continue;
            }
            if (at("::") && !(peek(1).text=="[" && peek(1).begin==peek().end)) break;
            if (take("::")) {
                auto marker=tokens_[pos_-1];
                if (!at("[") || peek().begin!=marker.end) fail("E_SYNTAX","explicit specialization uses the indivisible ::[ token",marker);
                get();
                if (!left.expression.specialization.empty()) fail("E_SYNTAX","repeated explicit specialization",marker);
                std::string path;
                std::optional<Expr> receiver;
                std::vector<Type> owner;
                const auto receiver_height=left.height;
                if (left.expression.kind==ExprKind::Name) path=left.expression.name;
                else if (left.expression.kind==ExprKind::Field && left.expression.args.size()==1) {
                    const auto& base=left.expression.args[0];
                    if (base.kind==ExprKind::Name && base.name!="None") {
                        path=base.name+"."+left.expression.name;
                        owner=base.specialization.values();
                    } else {
                        path=left.expression.name;
                        receiver=std::move(left.expression.args[0]);
                    }
                } else fail("E_UNSUPPORTED","specialization requires a named function, method or constructor",marker);
                if ((path=="Array" || path=="List") && !receiver) {
                    auto target=path=="Array"?array_type_tail():Type::list(type());
                    if (path=="List") require("]");
                    auto end=tokens_[pos_-1];
                    require("(");
                    left=call({Kind::Name,path,left.expression.span.begin,end.end},false);
                    left.expression.kind=path=="Array"?ExprKind::Array:ExprKind::List;
                    left.expression.name.clear();
                    left.expression.target=std::move(target);
                    continue;
                }
                std::vector<Type> args;
                do { args.push_back(type()); } while (take(",") && !at("]"));
                auto end=require("]");
                if (take("(")) {
                    Token target{Kind::Name,path,left.expression.span.begin,end.end};
                    left=call(target,false);
                    left.expression.owner_specialization=std::move(owner);
                    if (receiver) {
                        left.expression.kind=ExprKind::MemberCall;
                        left.expression.span.begin=receiver->span.begin;
                        if (!left.expression.labels.empty()) {
                            left.expression.labels.insert(left.expression.labels.begin(),"");
                            left.expression.label_spans.insert(left.expression.label_spans.begin(),receiver->span);
                        }
                        left.expression.args.insert(left.expression.args.begin(),std::move(*receiver));
                        left.height=height(std::max(left.height,receiver_height),marker);
                    }
                } else if (receiver) fail("E_UNSUPPORTED","specialized bound method values are not implemented yet; call the method",marker);
                left.expression.specialization=std::move(args);
                continue;
            }
            if (take(".")) {
                auto field=name();
                if (take("(")) {
                    auto receiver=std::move(left);
                    left=call(field,false);
                    // None is a nullary value. Keep its specialization and
                    // let the method result supply missing payload types.
                    if (receiver.expression.kind==ExprKind::Name && receiver.expression.name!="None") {
                        left.expression.name=receiver.expression.name+"."+left.expression.name;
                        left.expression.span.begin=receiver.expression.span.begin;
                        left.expression.owner_specialization=std::move(receiver.expression.specialization);
                    } else {
                        left.expression.kind=ExprKind::MemberCall;
                        left.expression.span.begin=receiver.expression.span.begin;
                        if (!left.expression.labels.empty()) {
                            left.expression.labels.insert(left.expression.labels.begin(),"");
                            left.expression.label_spans.insert(left.expression.label_spans.begin(),receiver.expression.span);
                        }
                        left.expression.args.insert(left.expression.args.begin(),std::move(receiver.expression));
                        left.height=height(std::max(left.height,receiver.height),field);
                    }
                    continue;
                }
                auto deep=height(left.height,field);
                std::vector<Expr> args; args.push_back(std::move(left.expression));
                left={{ExprKind::Field,std::move(args),std::string(field.text),{},span(field)},Root::Atom,deep};
                continue;
            }
            if (take("[")) {
                auto marker=tokens_[pos_-1];
                auto first_token=pos_;
                std::vector<Expr> args;
                args.push_back(std::move(left.expression));
                std::size_t deepest=left.height;
                std::uint8_t mask=0;
                auto slot=[&](unsigned flag) {
                    auto value=expression();
                    deepest=std::max(deepest,value.height);
                    args.push_back(std::move(value.expression));mask|=flag;
                };
                if (!at(":") && !at("::") && !at("]")) slot(1);
                auto first_end=pos_;
                bool double_colon=take("::");
                bool slice=double_colon || take(":");
                if (slice) {
                    if (!double_colon && !at(":") && !at("]")) slot(2);
                    if (double_colon || take(":")) {
                        if (!at("]")) slot(4);
                    }
                } else {
                    if (!(mask&1)) fail("E_SYNTAX","index expression is required",peek());
                    // A direct specialization at this index level needs
                    // grouping, unlike one inside a nested call/index.
                    unsigned nested=0;
                    for (auto i=first_token;i<first_end;++i) {
                        auto spelling=tokens_[i].text;
                        if (!nested && spelling=="::")
                            fail("E_SYNTAX","group explicit specialization inside an index",tokens_[i]);
                        if (spelling=="(" || spelling=="[") ++nested;
                        else if (spelling==")" || spelling=="]") --nested;
                    }
                }
                auto end=require("]");
                auto deep=height(deepest,marker);
                Expr expr{slice?ExprKind::Slice:ExprKind::Project,std::move(args),{},{},{file_,marker.begin,end.end}};
                if (slice) expr.slice_mask=mask;
                left={std::move(expr),Root::Atom,deep};
                continue;
            }
            if (take("(")) {
                auto marker=tokens_[pos_-1];
                auto callee=std::move(left);
                left=call(marker,false);
                left.expression.kind=ExprKind::IndirectCall;
                left.expression.name.clear();left.expression.span.begin=callee.expression.span.begin;
                if (!left.expression.labels.empty()) {
                    left.expression.labels.insert(left.expression.labels.begin(),"");
                    left.expression.label_spans.insert(left.expression.label_spans.begin(),callee.expression.span);
                }
                left.expression.args.insert(left.expression.args.begin(),std::move(callee.expression));
                left.height=height(std::max(left.height,callee.height),marker);
                continue;
            }
            if (at("as") && min<=11) {
                auto marker=get();
                if (left.root==Root::Cast) fail("E_SYNTAX","successive as conversions require grouping",marker);
                auto target=type();
                auto deep=height(left.height,marker);
                std::vector<Expr> args;
                args.push_back(std::move(left.expression));
                left={{ExprKind::Cast,std::move(args),{},{},span(marker),target},Root::Cast,deep};
                continue;
            }
            auto op=binary(peek().text);
            if (!op || op->priority<min) break;
            auto marker=get();
            if (op->kind==ExprKind::Power && left.root==Root::Cast)
                fail("E_SYNTAX","group the converted base before **",marker);
            auto right=expression(op->priority+(op->kind==ExprKind::Power?0:1));
            if (grouping_required(op->root,left.root) || grouping_required(op->root,right.root))
                fail("E_SYNTAX","explicit grouping required at this operator boundary",marker);
            const auto family=hir::chain_family(op->kind);
            auto& base=left.expression;
            const bool chain=base.kind==ExprKind::Chain;
            if (limits_.iterative_groups && family!=ExprKind::Literal &&
                family==hir::chain_family(chain?base.steps.front().kind:base.kind)) {
                if (!chain) {
                    std::vector<Expr> args;
                    args.push_back(std::move(base));
                    base={ExprKind::Chain,std::move(args),{},{},span(marker)};
                    left.height=height(left.height,marker);
                }
                base.steps.push_back({op->kind,span(marker)});
                base.args.push_back(std::move(right.expression));
                base.span=span(marker);
                left.height=std::max(left.height,height(right.height,marker));
                left.root=op->root;
                continue;
            }
            auto deep=height(std::max(left.height,right.height),marker);
            std::vector<Expr> args;
            args.reserve(2);
            args.push_back(std::move(left.expression)); args.push_back(std::move(right.expression));
            left={{op->kind,std::move(args),{},{},span(marker)},op->root,deep};
        }
        return left;
    }
    hir::MatchPattern simple_pattern() {
        Depth guard(*this);
        using K=hir::PatternKind;
        auto start=peek();
        hir::MatchPattern out{K::Wildcard,{}, {},{}, {},{},false,false,span(start)};
        if (take("_")) return out;
        if (take("val")) { auto id=name(); out.kind=K::Capture; out.name=std::string(id.text); out.span=span(id); return out; }
        if (take("=")) {
            auto id=name();out.kind=K::Value;out.name=std::string(id.text);out.span=span(id);
            while (take(".")) {auto field=name();out.name+="."+std::string(field.text);out.span.end=field.end;}
            return out;
        }
        if (start.kind==Kind::Text || start.kind==Kind::Bytes || start.kind==Kind::Char) {
            get();out.kind=K::Literal;out.literal=blob_literal(start);return out;
        }
        if (take("true") || take("false")) { out.kind=K::Literal; out.literal=Value::boolean(start.text=="true"); return out; }
        if (start.kind==Kind::Number || at("-")) {
            bool negative=take("-");
            auto token=require(Kind::Number,"expected integer pattern");
            auto value=numeric::parse_integer(token.text,limits_.numeric.bigint_bits,span(token));
            if (negative) {
                const Value* p=&value;
                value=numeric::evaluate(Op::Neg,value.type,std::span(&p,1),span(start),limits_.numeric.bigint_bits);
            }
            out.kind=K::Literal; out.literal=std::move(value); out.span.end=token.end; return out;
        }
        if (take("(")) {
            if (take(")")) { out.kind=K::Literal; out.literal=Value::unit(); out.span.end=tokens_[pos_-1].end; return out; }
            auto first=pattern();
            if (!take(",")) { require(")"); return first; }
            out.kind=K::Tuple; out.children.push_back(std::move(first));
            while (!at(")")) { out.children.push_back(pattern()); if (!take(",")) break; }
            auto end=require(")"); out.span.end=end.end; return out;
        }
        if (take("[")) {
            out.kind=K::Sequence;
            while (!at("]")) {
                if (take("*")) {
                    const auto star=tokens_[pos_-1];
                    if (out.gap) fail("E_PATTERN","only one rest is allowed per sequence pattern",peek());
                    if (!take("_")) {
                        (void)take("val");
                        auto rest=name();
                        out.name=std::string(rest.text);
                    }
                    out.gap=out.children.size();
                    out.rest_span=Span{file_,star.begin,tokens_[pos_-1].end};
                } else out.children.push_back(pattern());
                if (!take(",")) break;
            }
            out.span.end=require("]").end;
            return out;
        }
        bool record=take("record");
        if (record) out.kind=K::Record;
        else {
            auto id=name(); out.kind=K::Constructor; out.name=std::string(id.text);
            while (take(".")) {
                auto member=name();
                out.name+="."+std::string(member.text);
                out.span.end=member.end;
            }
            if (!at("(") && out.name.find('.')==std::string::npos && !(id.text.front()>='A' && id.text.front()<='Z')) {
                out.kind=K::Capture;out.span=span(id);return out;
            }
        }
        if (record || at("(")) {
            require("("); out.has_payload=true;
            if (at(")")) fail("E_SYNTAX","empty constructor pattern is written without parentheses",peek());
            do {
                auto label=peek();
                if (take("*")) {
                    out.rest_span=Span{file_,label.begin,require("_").end};
                    out.rest=true;
                    (void)take(",");
                    break;
                }
                std::string name_label;
                if (record || (peek().kind==Kind::Name && peek(1).text=="=")) {
                    auto id=name(); require("="); name_label=std::string(id.text);
                }
                out.labels.push_back(std::move(name_label)); out.label_spans.push_back(span(label));
                out.children.push_back(pattern());
            } while (take(",") && !at(")"));
            auto end=require(")"); out.span.end=end.end;
        }
        return out;
    }
    hir::MatchPattern pattern() {
        Depth guard(*this);
        auto first=simple_pattern();
        if (!take("|")) return first;
        hir::MatchPattern out{hir::PatternKind::Alternative,{}, {},{}, {},{},false,false,first.span};
        out.children.push_back(std::move(first));
        do { out.children.push_back(simple_pattern()); } while (take("|"));
        out.span.end=out.children.back().span.end;
        return out;
    }
    std::optional<Expr> case_guard() {
        if (take("if")) return expression().expression;
        return {};
    }
    Stmt match_statement(Token start,hir::MatchMode mode) {
        Depth guard(*this);
        auto subject=transfer_or_expression();
        require(":"); end_line(); require(Kind::Indent,"expected case arms");
        Stmt result{StmtKind::Match,{},{},{std::move(subject)},{},{},span(start)};
        result.match_mode=mode;
        while (peek().kind!=Kind::Dedent && peek().kind!=Kind::End) {
            auto marker=require("case");
            auto p=pattern();
            result.cases.push_back({std::move(p),case_guard(),suite(),span(marker)});
        }
        if (result.cases.empty()) fail("E_SYNTAX","match requires at least one case",peek());
        require(Kind::Dedent,"expected end of match");
        return result;
    }
    std::vector<Stmt> suite() {
        Depth guard(*this);
        require(":"); end_line();
        require(Kind::Indent,"expected indented block");
        std::vector<Stmt> out;
        bool seen=false;
        while (peek().kind!=Kind::Dedent && peek().kind!=Kind::End) {
            seen=true;
            auto marker=peek();
            if (auto stmt=statement()) out.push_back(std::move(*stmt));
            else if (peek().kind==Kind::Dedent)
                // Preserve a trailing pass so an earlier expression cannot
                // accidentally become the value of the block.
                out.push_back(Stmt{StmtKind::Scope,{},{},{},{},{},span(marker)});
        }
        if (!seen) fail("E_SYNTAX","empty block; use pass",peek());
        require(Kind::Dedent,"expected end of block");
        return out;
    }
    Stmt loop_match(hir::MatchPattern test,Expr subject,StmtKind on_miss,const Span& site,
                    std::optional<Expr> guard,std::vector<Stmt> body) {
        Stmt branch{StmtKind::Match,{},{},{std::move(subject)},{},{},site};
        branch.cases.push_back({std::move(test),std::move(guard),std::move(body),site});
        hir::MatchPattern any{hir::PatternKind::Wildcard,{},{},{},{},{},false,false,site};
        Stmt fallback{on_miss,{},{},{},{},{},site};
        branch.cases.push_back({std::move(any),{},{std::move(fallback)},site,true});
        return branch;
    }
    Stmt repeat_match(hir::MatchPattern test,Expr subject,const Span& site,
                      std::optional<Expr> guard,std::vector<Stmt> body) {
        Expr repeat{ExprKind::Literal,{},{},Value::boolean(true),site};
        Stmt loop{StmtKind::While,{},{},{std::move(repeat)},{},{},site};
        loop.body.push_back(loop_match(std::move(test),std::move(subject),StmtKind::Break,site,
                                      std::move(guard),std::move(body)));
        return loop;
    }
    Stmt pull_loop(hir::BindingPattern item,Expr source,const Span& site,std::vector<Stmt> body) {
        // Evaluate the step in the caller's scope on every iteration. The
        // ordinary match and loop machinery handles loans, ? and cleanup.
        hir::MatchPattern some{hir::PatternKind::Constructor,std::string(hir::pull_some_pattern),
                               {},{},{},{},false,true,source.span};
        some.children.push_back({hir::PatternKind::Capture,std::move(item.name),{},{},{},{},false,false,item.span});
        return repeat_match(std::move(some),std::move(source),site,{},std::move(body));
    }
    Stmt if_statement(Token start) {
        Depth guard(*this);
        std::optional<hir::MatchPattern> test;
        if (take("case")) {
            test=pattern();
            require("=");
        }
        auto condition=test?transfer_or_expression():expression().expression;
        auto predicate=test?case_guard():std::nullopt;
        auto yes=suite();
        std::vector<Stmt> alternate;
        auto otherwise=peek();
        if (at("elif")) alternate.push_back(if_statement(get()));
        else if (take("else")) alternate=suite();
        if (test) {
            // Keep the fallback lazy. An omitted else must stay absent so
            // coverage, must-use and resource checks see the unmatched path.
            Stmt branch{StmtKind::Match,{},{},{std::move(condition)},{},{},span(start)};
            branch.cases.push_back({std::move(*test),std::move(predicate),std::move(yes),span(start)});
            if (!alternate.empty()) {
                auto at=span(otherwise);
                hir::MatchPattern any{hir::PatternKind::Wildcard,{},{},{},{},{},false,false,at};
                branch.cases.push_back({std::move(any),{},std::move(alternate),at});
            }
            return branch;
        }
        return {StmtKind::If,{},{},{std::move(condition)},std::move(yes),std::move(alternate),span(start)};
    }
    Expr transfer_or_expression() {
        if (!take("take")) return expression().expression;
        auto source=name();
        Expr result{ExprKind::Name,{},std::string(source.text),{},span(source)};
        result.argument_mode=hir::ParameterMode::Take;
        std::size_t depth=1;
        while (take("?")) {
            auto marker=tokens_[pos_-1];
            depth=height(depth,marker);
            std::vector<Expr> args;
            args.push_back(std::move(result));
            result={ExprKind::Propagate,std::move(args),{},{},span(marker)};
        }
        return result;
    }
    Stmt with_statement(Token start) {
        hir::BindingPattern target{"_",{},span(start)};
        if (take("val")) {
            target=binding_pattern();
            require("=");
        }
        auto source=transfer_or_expression();
        Stmt out{StmtKind::Scope,{},{},{std::move(source)},suite(),{},span(start)};
        if (target.name.empty() || target.name=="_") out.pattern=std::move(target);
        else out.name=std::move(target.name);
        return out;
    }
    bool starts_value_block() const {
        if (!at("with")) return at("if") || at("match") || at("do");
        // The task-group grammar parses spawn/join as a single expression.
        return !(peek(1).text=="val" && peek(3).text=="=" && peek(4).text=="tasks" &&
                 peek(5).text=="." && peek(6).text=="scope");
    }

    // Value blocks share match's lexical scopes, result join, cleanup and
    // prepared assignment target. Only a final block is in value position.
    Stmt as_value_block(Stmt source,hir::MatchMode mode) {
        Depth guard(*this);
        using K=hir::PatternKind;
        const auto site=source.span;
        Stmt result{StmtKind::Match,{},{},{{ExprKind::Literal,{},{},Value::unit(),site}},{},{},site};
        if (source.kind==StmtKind::Match) result=std::move(source);
        else {
            auto arm=[&](std::optional<Expr> test,std::vector<Stmt> body,const Span& at) {
                hir::MatchPattern any{K::Wildcard,{},{},{},{},{},false,false,at};
                result.cases.push_back({std::move(any),std::move(test),std::move(body),at});
            };
            if (source.kind==StmtKind::Scope) {
                if (source.name.empty() && !source.pattern) arm({},std::move(source.body),site);
                else {
                    arm({}, {},site);
                    result.cases.back().body.push_back(std::move(source));
                }
            }
            else {
                for (;;) {
                    arm(std::move(source.expressions.front()),std::move(source.body),source.span);
                    if (source.alternate.empty()) {
                        if (interactive_ && trailing_layout()) throw IncompleteInput{};
                        throw Diagnostic("E_SYNTAX","a value-producing if requires an else branch",source.span);
                    }
                    if (source.alternate.size()!=1 || source.alternate.front().kind!=StmtKind::If) {
                        auto at=source.alternate.front().span;
                        arm({},std::move(source.alternate),at);
                        break;
                    }
                    auto next=std::move(source.alternate.front());
                    source=std::move(next);
                }
            }
        }
        result.match_mode=mode;
        for (auto& arm:result.cases) if (!arm.body.empty()) {
            auto& tail=arm.body.back();
            if (tail.kind==StmtKind::Scope && (!tail.name.empty() || tail.pattern)) {
                Stmt body{StmtKind::Scope,{},{},{},std::move(tail.body),{},tail.span};
                tail.body.clear();
                tail.body.push_back(as_value_block(std::move(body),hir::MatchMode::Statement));
            } else if (tail.kind==StmtKind::If || (tail.kind==StmtKind::Scope && tail.name.empty() && !tail.pattern && !tail.body.empty()) ||
                (tail.kind==StmtKind::Match && tail.match_mode==hir::MatchMode::Statement))
                tail=as_value_block(std::move(tail),hir::MatchMode::Statement);
        }
        return result;
    }
    Stmt do_statement(Token token) {
        std::optional<Type> result;
        if (take("->")) result=type();
        Stmt scope{StmtKind::Scope,{},{},{},suite(),{},span(token)};
        if (!result) return scope;
        // The last expression has the same checking and cleanup as an
        // explicit return, but its destination belongs to this block.
        Stmt block{StmtKind::LocalBlock,{},std::move(result),{},{},{},span(token)};
        block.body.push_back(as_value_block(std::move(scope),hir::MatchMode::Return));
        return block;
    }
    Stmt value_block(Token start,hir::MatchMode mode) {
        auto token=get();
        auto source=token.text=="match"?match_statement(token,mode):
            token.text=="if"?if_statement(token):token.text=="with"?with_statement(token):do_statement(token);
        if (source.kind==StmtKind::LocalBlock) {
            Stmt scope{StmtKind::Scope,{},{},{},{},{},span(token)};
            scope.body.push_back(std::move(source));
            source=std::move(scope);
        }
        auto result=as_value_block(std::move(source),mode);
        result.span=span(start);
        return result;
    }
    Value blob_literal(Token token) {
        bool bytes=token.kind==Kind::Bytes,character=token.kind==Kind::Char;
        bool fragment=token.kind==Kind::FormatText;
        bool raw=!fragment && token.text.starts_with("r\"");
        std::size_t opening=(bytes || raw)?1:0;
        bool triple=!character && token.text.substr(opening).starts_with("\"\"\"");
        auto quotes=triple?3u:1u;
        auto begin=fragment?0:opening+quotes;
        auto end=fragment?token.text.size():token.text.size()-quotes;
        std::string out;
        auto char_error=[&](std::size_t i,std::size_t width,std::string message) -> void {
            throw Diagnostic("E_LITERAL",std::move(message),{file_,token.begin+i,token.begin+i+width},
                             {{"Char literal starts here",{file_,token.begin,token.begin+1}}});
        };
        for (std::size_t i=begin;i<end;++i) {
            char c=token.text[i];
            if (character && !out.empty())
                char_error(i,utf8::width(token.text,i),"Char literal contains a second Unicode scalar");
            if (character && c!='\\') {
                auto width=utf8::width(token.text,i);
                out.append(token.text.substr(i,width));i+=width-1;continue;
            }
            // CRLF is a physical source newline, even inside triple data.
            if (c=='\r' && i+1<end && token.text[i+1]=='\n') {out.push_back('\n');++i;continue;}
            if (c!='\\' || raw) {
                if (bytes && static_cast<unsigned char>(c)>=128)
                    fail("E_LITERAL","Bytes literal permits only ASCII source characters",token);
                out.push_back(c);
                if (fragment && (c=='{' || c=='}')) ++i; // the lexer validated a doubled brace
                continue;
            }
            auto next=i;
            auto value=decode_escape(token.text,next,end,bytes,[&](std::string message,std::size_t first,std::size_t last) {
                throw Diagnostic("E_LITERAL",std::move(message),{file_,token.begin+first,token.begin+last});
            });
            if (bytes) out.push_back(static_cast<char>(value));
            else utf8::append_scalar(out,value);
            i=next-1;
        }
        if (character) {
            if (out.empty()) char_error(end,1,"Char literal must contain one Unicode scalar");
            return Value::character(utf8::decode_scalar(out,0));
        }
        if (out.size()>limits_.numeric.blob_bytes) fail("E_LIMIT","Text/Bytes literal exceeds byte budget",token);
        return Value::blob(bytes?Type::bytes():Type::text(),std::move(out));
    }
    std::string assertion_message(Token token) {
        auto value=blob_literal(token);
        if (!value.type.is_text()) fail("E_TYPE","assertion message must be Text",token);
        if (value.data.size()>65536) fail("E_LIMIT","assertion diagnostic message exceeds implementation budget",token);
        return value.data.bytes();
    }
    Expr task_scope(Token start) {
        Depth guard(*this);
        require("val");
        auto group=name();
        require("="); require("tasks"); require("."); require("scope"); require("(");
        if (take("deterministic")) {require("=");require("true");}
        require(")"); require(":"); end_line();
        require(Kind::Indent,"expected task group body");
        std::vector<std::string> handles;
        std::vector<Expr> calls;
        std::unordered_set<std::string_view> bound{group.text};
        while (take("val")) {
            auto task=name();
            if (!bound.insert(task.text).second) fail("E_TASK","duplicate task or group name",task);
            handles.emplace_back(task.text);
            require("="); require(group.text); require("."); require("spawn"); require("(");
            auto site=peek();
            auto job=expression().expression;
            if (job.kind!=ExprKind::Lambda || !job.lambda_parameters.empty())
                fail("E_TASK","spawn expects a zero-argument lambda",site);
            // Handles belong to the scope protocol, even inside a nested
            // expression. A lambda parameter may shadow a handle locally.
            auto validate=[&](auto&& self,const Expr& e)->void {
                if (e.argument_mode!=ParameterMode::Value && e.argument_mode!=ParameterMode::Borrow &&
                    e.argument_mode!=ParameterMode::Take)
                    throw Diagnostic("E_TASK","task captures allow values, borrows and explicit take",e.span);
                if ((e.kind==ExprKind::Name || e.kind==ExprKind::Call) &&
                    bound.contains(std::string_view(e.name).substr(0,e.name.find('.'))))
                    throw Diagnostic("E_TASK","task and group handles cannot be captured",e.span);
                std::vector<std::string_view> hidden;
                for (const auto& param:e.lambda_parameters)
                    if (auto node=bound.extract(param.name);node) hidden.push_back(node.value());
                for (const auto& arg:e.args) self(self,arg);
                bound.insert(hidden.begin(),hidden.end());
            };
            validate(validate,job.args.front());
            calls.push_back(std::move(job));
            require(")");end_line();
        }
        if (calls.size()<2 || calls.size()>16) fail("E_TASK","expected 2 to 16 tasks",start);
        require("(");
        TaskJoins joins;
        Span first_question;
        std::vector<Span> join_sites;
        for (std::size_t i=0;i<handles.size();++i) {
            if (i) require(",");
            auto join=peek();
            require(group.text);require(".");require("join");require("(");
            auto task=name();
            if (task.text!=handles[i]) fail("E_TASK","join each task once in spawn order; expected "+handles[i],task);
            require(")");
            if (take("?")) {
                if (!joins.checked) first_question=span(tokens_[pos_-1]);
                joins.checked|=1u<<i;
            }
            join_sites.push_back({file_,join.begin,tokens_[pos_-1].end});
        }
        require(")"); end_line(); require(Kind::Dedent,"expected end of task group");
        Expr result{ExprKind::TaskScope,std::move(calls),{},{},span(start)};
        result.labels=std::move(handles);
        result.label_spans=std::move(join_sites);
        result.joins=joins;
        if (joins.checked) return {ExprKind::Propagate,{std::move(result)},{},{},std::move(first_question)};
        return result;
    }
    std::optional<Stmt> statement() {
        auto start=peek();
        if (take("with")) return with_statement(start);
        if (take("pass")) { end_line(); return {}; }
        if (take("assert")) {
            if (starts_value_block()) return value_block(start,hir::MatchMode::Assert);
            Stmt out{StmtKind::Assert,{},{},{expression().expression},{},{},span(start)};
            if (take(",")) {
                if (peek().kind!=Kind::Text) fail("E_UNSUPPORTED","dynamic assertion messages require runtime Text",peek());
                out.diagnostic=assertion_message(get());
            }
            end_line();
            return out;
        }
        if (at("requires") || at("ensures") || at("effects") || at("captures"))
            fail("E_SYNTAX","contract clauses belong before executable statements in a function",peek());
        if (take("match")) return match_statement(start,hir::MatchMode::Statement);
        if (take("if")) return if_statement(start);
        if (take("while")) {
            if (take("case")) {
                auto test=pattern();
                require("=");
                auto subject=transfer_or_expression();
                auto site=span(start);
                auto guard=case_guard();
                return repeat_match(std::move(test),std::move(subject),site,std::move(guard),suite());
            }
            auto cond=expression().expression;
            return Stmt{StmtKind::While,{},{},{std::move(cond)},suite(),{},span(start)};
        }
        if (take("for")) {
            if (take("case")) {
                auto test=pattern();
                const bool pull=take("from");
                if (!pull) require("in");
                auto source=expression().expression;
                auto site=span(start);
                hir::BindingPattern item{"<for case item>",{},site};
                Expr subject{ExprKind::Name,{},item.name,{},site};
                auto guard=case_guard();
                std::vector<Stmt> body;
                body.push_back(loop_match(std::move(test),std::move(subject),StmtKind::Continue,site,
                                          std::move(guard),suite()));
                if (pull) return pull_loop(std::move(item),std::move(source),site,std::move(body));
                Stmt loop{StmtKind::For,{},{},{std::move(source)},std::move(body),{},site};
                loop.pattern=std::move(item);
                return loop;
            }
            auto pattern=binding_pattern();
            const bool pull=take("from");
            if (!pull) require("in");
            auto source=expression().expression;
            if (pull) {
                // Use a normal binding, including its must-use checks for _.
                const auto site=span(start);
                hir::BindingPattern item{"<pulled item>",{},site};
                Expr value{ExprKind::Name,{},item.name,{},site};
                Stmt binding{StmtKind::Val,{},{},{std::move(value)},{},{},site};
                binding.pattern=std::move(pattern);
                auto body=suite();
                body.insert(body.begin(),std::move(binding));
                return pull_loop(std::move(item),std::move(source),site,std::move(body));
            }
            Stmt out{StmtKind::For,{},{},{std::move(source)},suite(),{},span(start)};
            out.pattern=std::move(pattern);
            return out;
        }
        if (take("do")) return do_statement(start);
        if (take("defer")) return Stmt{StmtKind::Defer,{},{},{},suite(),{},span(start)};
        if (take("break") || take("continue")) {
            end_line(); return Stmt{start.text=="break"?StmtKind::Break:StmtKind::Continue,{},{},{},{},{},span(start)};
        }
        if (take("return")) {
            if (starts_value_block()) return value_block(start,hir::MatchMode::Return);
            std::vector<Expr> args;
            if (peek().kind!=Kind::Newline) args.push_back(transfer_or_expression());
            end_line(); return Stmt{StmtKind::Return,{},{},std::move(args),{},{},span(start)};
        }
        if (take("val") || take("var")) {
            auto pattern=binding_pattern();
            std::optional<Type> annotation;
            if (take(":")) annotation=type();
            require("=");
            if (starts_value_block()) {
                auto stmt=value_block(start,start.text=="val"?hir::MatchMode::Val:hir::MatchMode::Var);
                stmt.annotation=std::move(annotation);
                if (!pattern.name.empty() && pattern.name!="_") stmt.name=std::move(pattern.name);
                else stmt.pattern=std::move(pattern);
                return stmt;
            }
            bool scoped=take("with");
            bool borrowed=!scoped && take("borrow");
            auto value=scoped?task_scope(start):transfer_or_expression();
            if (borrowed) {
                if (start.text!="val" || annotation || pattern.name.empty() || pattern.name=="_" ||
                    value.kind!=ExprKind::Slice || (value.slice_mask&4))
                    fail("E_ACCESS","use val name = borrow bytes[begin:end] without a stride",start);
                value.argument_mode=hir::ParameterMode::Borrow;
            }
            if (!scoped) end_line();
            Stmt stmt{start.text=="val"?StmtKind::Val:StmtKind::Var,{},annotation,{std::move(value)},{},{},pattern.span};
            if (!pattern.name.empty() && pattern.name!="_") stmt.name=std::move(pattern.name);
            else stmt.pattern=std::move(pattern);
            return stmt;
        }
        if (start.kind==Kind::Name && !reserved.contains(start.text)) {
            // Look ahead only along a complete lvalue path. An '=' inside
            // an index's nested call/specialization is not an assignment.
            std::size_t offset=1;
            while (true) {
                if (peek(offset).kind==Kind::Symbol && peek(offset).text=="." &&
                    peek(offset+1).kind==Kind::Name && !reserved.contains(peek(offset+1).text)) {
                    offset+=2;
                } else if (peek(offset).kind==Kind::Symbol && peek(offset).text=="[") {
                    unsigned square=1;++offset;
                    // A REPL cell can terminate with Pending instead of End.
                    // peek clamps beyond EOF, so bound the scan by actual tokens.
                    while (square && offset<tokens_.size()-pos_ && peek(offset).kind!=Kind::Newline) {
                        if (peek(offset).kind==Kind::Symbol) {
                            if (peek(offset).text=="[") ++square;
                            else if (peek(offset).text=="]") --square;
                        }
                        ++offset;
                    }
                    if (square) break;
                } else break;
            }
            if (auto op=assignment(peek(offset).text)) {
                get();
                std::vector<hir::TargetAccess> path;
                while (at(".") || at("[")) {
                    if (take(".")) {
                        auto field=name();
                        path.push_back({std::string(field.text),{},span(field)});
                    } else {
                        auto marker=get();
                        auto first=pos_;
                        auto index=expression().expression;
                        auto last=pos_;
                        if (at(":") || at("::")) fail("E_UNSUPPORTED","slice assignment is not implemented yet",peek());
                        auto end=require("]");
                        unsigned nested=0;
                        for (auto i=first;i<last;++i) if (tokens_[i].kind==Kind::Symbol) {
                            auto spelling=tokens_[i].text;
                            if (!nested && spelling=="::")
                                fail("E_SYNTAX","group explicit specialization inside an index",tokens_[i]);
                            if (spelling=="(" || spelling=="[") ++nested;
                            else if (spelling==")" || spelling=="]") --nested;
                        }
                        path.push_back({{},std::move(index),{file_,marker.begin,end.end}});
                    }
                    if (path.size()>limits_.nesting) fail("E_LIMIT","assignment path nesting budget exhausted",start);
                }
                get();
                if (starts_value_block()) {
                    auto stmt=value_block(start,hir::MatchMode::Assign);
                    stmt.name=std::string(start.text);
                    stmt.match_assignment=*op;
                    stmt.target_path=std::move(path);
                    return stmt;
                }
                auto value=*op==StmtKind::Assign?transfer_or_expression():expression().expression;
                end_line();
                Stmt stmt{*op,std::string(start.text),{},{std::move(value)},{},{},span(start)};
                stmt.target_path=std::move(path);
                return stmt;
            }
        }
        bool ignore=take("ignore");
        if (ignore && starts_value_block()) return value_block(start,hir::MatchMode::Ignore);
        auto value=expression().expression;
        end_line();
        return Stmt{ignore?StmtKind::Ignore:StmtKind::Evaluate,{},{},{std::move(value)},{},{},span(start)};
    }
    hir::Definition function(bool declaration=false) {
        auto marker=require("function");
        auto id=name();
        if (id.text=="Array" || id.text=="Shared") fail("E_NAME","cannot redeclare core type constructor",id);
        auto generics=generic_parameters(true,!declaration);
        require("(");
        std::vector<hir::Parameter> params;
        std::map<std::size_t,Expr> defaults;
        if (!at(")")) {
            do {
                auto mode=hir::ParameterMode::Value;
                if (take("borrow")) mode=hir::ParameterMode::Borrow;
                else if (take("inout")) mode=hir::ParameterMode::Inout;
                else if (take("take")) mode=hir::ParameterMode::Take;
                else if (take("share")) mode=hir::ParameterMode::Share;
                auto p=name(); require(":");
                if (at("Bytes") && peek(1).text=="[" && peek(2).text==":") {
                    if (mode!=hir::ParameterMode::Borrow)
                        fail("E_ACCESS","a Bytes[:] parameter requires borrow",p);
                    require("Bytes"); require("["); require(":"); require("]");
                    if (at("=")) fail("E_ACCESS","a borrowed byte range cannot have a default",p);
                    params.push_back({std::string(p.text),hir::byte_range_type(),span(p),mode});
                } else params.push_back({std::string(p.text),type(),span(p),mode});
                if (take("=")) {
                    if (declaration) fail("E_INTERFACE","interface requirements cannot supply defaults",p);
                    defaults.emplace(params.size()-1,expression().expression);
                } else if (!defaults.empty()) fail("E_ARGUMENT","required parameter follows a default parameter",p);
            } while (take(",") && !at(")"));
        }
        require(")");
        auto result=take("->")?type():Type::unit();
        hir::Definition out{std::string(id.text),std::move(params),result,{},{file_,marker.begin,id.end},std::move(generics)};
        out.parameter_defaults=std::move(defaults);
        if (declaration && !out.generic_parameters.empty())
            fail("E_UNSUPPORTED","generic interface methods are not implemented yet",id);
        if (declaration && !at(":")) { end_line(); return out; }
        Depth guard(*this);
        require(":"); end_line(); require(Kind::Indent,"expected function body");
        unsigned phase=0;
        bool executable=false,clause=false;
        while (peek().kind!=Kind::Dedent && peek().kind!=Kind::End) {
            auto site=peek();
            if (take("requires")) {
                if (phase>0) fail("E_SYNTAX","requires clauses must precede ensures, effects and body",site);
                out.preconditions.push_back({expression().expression,span(site)}); end_line(); clause=true;
            } else if (take("ensures")) {
                if (phase>1) fail("E_SYNTAX","ensures clauses must precede effects and body",site);
                phase=1; out.postconditions.push_back({expression().expression,span(site)}); end_line(); clause=true;
            } else if (take("effects")) {
                if (phase>1) fail("E_SYNTAX","duplicate or misplaced effects clause",site);
                phase=2;
                if (take("pure")) fail("E_SYNTAX","use effects [] for an empty effect set",site);
                auto [bound,end]=effect_bound();
                out.effect_upper=bound;out.effect_span={file_,site.begin,end.end};
                end_line(); clause=true;
            } else if (at("captures")) fail("E_UNSUPPORTED","explicit captures are not implemented yet",site);
            else {
                if (declaration) fail("E_SYNTAX","interface signatures contain only contract clauses",site);
                phase=3; executable=true;
                if (auto stmt=statement()) out.body.push_back(std::move(*stmt));
            }
        }
        if (!declaration && !executable && interactive_ && trailing_layout()) throw IncompleteInput{};
        if ((!declaration && !executable) || (declaration && !clause))
            fail("E_SYNTAX",declaration?"empty interface contract block":"function requires executable body; use pass",peek());
        auto last=pos_-1;
        while (tokens_[last].kind==Kind::Dedent) --last;
        out.source_extent=Span{file_,marker.begin,tokens_[last].end};
        require(Kind::Dedent,"expected end of function");
        return out;
    }
    hir::InterfaceRef interface_ref() {
        auto id=path(name());
        hir::InterfaceRef out{std::move(id.text),std::move(id.span)};
        if (take("[")) {
            do { out.arguments.push_back(type()); } while (take(",") && !at("]"));
            require("]");
        }
        return out;
    }
    std::vector<hir::GenericParameter> generic_parameters(bool allow_constraints=false,bool allow_lengths=false) {
        std::vector<hir::GenericParameter> result;
        if (!take("[")) return result;
        do {
            const bool length=allow_lengths && take("comptime");
            if (at("comptime")) fail("E_UNSUPPORTED","inferred lengths require a function definition",peek());
            if (!length && !result.empty() && result.back().array_length)
                fail("E_TYPE","declare type parameters before inferred lengths",peek());
            auto token=name();
            if (builtin_types.contains(token.text)) fail("E_NAME","generic parameter cannot shadow a built-in type",token);
            hir::GenericParameter parameter{std::string(token.text),span(token)};
            parameter.array_length=length;
            if (length) {
                if (take(":") && type()!=Type::natural(64))
                    fail("E_TYPE","an inferred Array length has type UInt[64]",token);
            } else if (take(":")) {
                if (!allow_constraints) fail("E_UNSUPPORTED","constraints on generic data types are not implemented yet",peek());
                do { parameter.constraints.push_back(interface_ref()); } while (take("&"));
            }
            result.push_back(std::move(parameter));
        } while (take(",") && !at("]"));
        require("]");
        return result;
    }
    hir::StructureDefinition structure(bool serialize,bool deserialize,std::vector<HeaderField>* header) {
        require("struct"); auto id=name();
        if (builtin_types.contains(id.text)) fail("E_NAME","cannot redeclare a built-in type",id);
        auto generics=generic_parameters();
        require(":"); end_line(); require(Kind::Indent,"expected structure fields or pass");
        hir::StructureDefinition out{std::string(id.text),{},span(id),std::move(generics)};
        out.serialize=serialize;
        out.deserialize=deserialize;
        std::set<std::string> wire_names;
        if (take("pass")) {
            end_line(); require(Kind::Dedent,"pass must be the only item in an empty structure");
            return out;
        }
        while (peek().kind!=Kind::Dedent && peek().kind!=Kind::End) {
            if (take("invariant")) {
                auto marker=tokens_[pos_-1];
                out.invariants.push_back({expression().expression,span(marker)});
                end_line();continue;
            }
            std::optional<std::string> wire;
            if (header) header->emplace_back();
            auto header_constant=[&](const std::string& label) {
                auto n=require(Kind::Number,"expected unsigned "+label+" value");
                try {
                    // The signed arbitrary integer parser includes a sign bit.
                    return numeric::parse_integer(n.text,65,span(n)).bits.getLimitedValue();
                } catch (const Diagnostic& error) {
                    if (error.code!="E_LIMIT") throw;
                    fail("E_DERIVE",label+" value exceeds UInt[64]",n);
                }
            };
            while (take("@")) {
                auto attribute=name();
                if (header && attribute.text=="until") {
                    auto& marker=header->back().until;
                    if (marker) fail("E_DERIVE","duplicate @until",attribute);
                    require("(");
                    auto value=header_constant("@until");
                    if (value>255) fail("E_DERIVE","@until expects a byte",attribute);
                    marker=unsigned(value);
                    require(")");
                    end_line();
                    continue;
                }
                if (header && attribute.text=="extended") {
                    auto& ext=header->back().extended;
                    if (ext) fail("E_DERIVE","duplicate @extended",attribute);
                    require("(");
                    auto bits=header_constant("@extended");
                    require(",");
                    auto tag=header_constant("@extended");
                    if (!bits || bits>8 || !tag || tag>=(1u<<bits)-1)
                        fail("E_DERIVE","@extended needs two consecutive tags fitting a 1..8 bit prefix",attribute);
                    auto width=[&]() {
                        require(",");
                        auto t=type();
                        if (t.kind!=TypeKind::Unsigned || t.overflow!=OverflowPolicy::Checked ||
                            (t.bits!=8 && t.bits!=16 && t.bits!=32 && t.bits!=64))
                            fail("E_DERIVE","@extended expects UInt[8/16/32/64] extensions",attribute);
                        return t.bits;
                    };
                    auto small=width(), large=width();
                    bool offset=take(",");
                    if (offset) require("offset");
                    if (small>=large || (offset && large==64))
                        fail("E_DERIVE","@extended needs increasing widths and offsets must fit UInt[64]",attribute);
                    require(")");
                    ext=HeaderExtension{unsigned(bits),unsigned(tag),small,large,offset};
                    end_line();
                    continue;
                }
                if (header && attribute.text=="switch") {
                    auto& opt=header->back();
                    if (!opt.discriminator.empty()) fail("E_DERIVE","duplicate @switch",attribute);
                    require("(");
                    opt.discriminator=path(name()).text;
                    while (take(",")) {
                        if (take("_")) {
                            require(":");
                            if (!opt.fallback.empty()) fail("E_DERIVE","duplicate fallback",attribute);
                            opt.fallback=name().text;
                        } else {
                            auto tag=header_constant("@switch");
                            require(":");
                            if (!opt.cases.emplace(tag,std::string(name().text)).second)
                                fail("E_DERIVE","duplicate @switch tag",attribute);
                        }
                    }
                    require(")");
                    if (opt.cases.empty() || opt.fallback.empty())
                        fail("E_DERIVE","@switch requires at least one tag and a _: fallback",attribute);
                    end_line();
                    continue;
                }
                if (header && attribute.text=="when") {
                    auto& when=header->back().when;
                    if (when) fail("E_DERIVE","duplicate @when",attribute);
                    require("(");
                    auto field=path(name());
                    auto& mask=header->back().mask;
                    if (take("&")) {
                        mask=header_constant("@when mask");
                        if (!*mask) fail("E_DERIVE","@when mask cannot be zero",attribute);
                    }
                    require(",");
                    auto expected=header_constant("@when");
                    if (mask && (expected & ~*mask))
                        fail("E_DERIVE","@when value sets bits outside the mask",attribute);
                    when=std::pair{std::string(field.text),expected};
                    require(")");
                    end_line();
                    continue;
                }
                if (header && (attribute.text=="length" || attribute.text=="count")) {
                    auto& size=attribute.text=="count"?header->back().count:header->back().length;
                    auto label="@"+std::string(attribute.text);
                    if (size) fail("E_DERIVE","duplicate "+label,attribute);
                    require("(");
                    if (peek().kind==Kind::Name && peek(1).text!="[") {
                        size.source=path(name()).text;
                        auto scale=[&]() -> std::uint64_t {
                            if (!take("*")) return 1;
                            auto factor=header_constant(label);
                            if (!factor) fail("E_DERIVE","size multiplier must be positive",attribute);
                            return factor;
                        };
                        size.scale=scale();
                        if (peek().text=="+" || peek().text=="-") {
                            size.subtract=take("-");
                            if (!size.subtract) require("+");
                            if (peek().kind==Kind::Name) {
                                size.other=path(name()).text;
                                size.other_scale=scale();
                            } else size.offset=header_constant(label);
                        }
                        if (peek().text!=")") fail("E_DERIVE","expected field, optional scale and offset",attribute);
                    } else {
                        auto prefix=type();
                        if (prefix.kind!=TypeKind::Unsigned || prefix.overflow!=OverflowPolicy::Checked ||
                            (prefix.bits!=8 && prefix.bits!=16 && prefix.bits!=32 && prefix.bits!=64))
                            fail("E_DERIVE",label+" requires an earlier UInt field or UInt[8/16/32/64]",attribute);
                        size.bits=prefix.bits;
                    }
                    require(")");
                    end_line();
                    continue;
                }
                if (header && (attribute.text=="little_endian" || attribute.text=="uleb128" || attribute.text=="rest" || attribute.text=="body_length" ||
                               attribute.text=="frame_length" || attribute.text=="prefix_int")) {
                    auto& flag=attribute.text=="frame_length"?header->back().frame_length:
                               attribute.text=="body_length"?header->back().body_length:
                               attribute.text=="prefix_int"?header->back().prefix_int:
                               attribute.text=="rest"?header->back().rest:
                               attribute.text=="uleb128"?header->back().uleb128:header->back().little;
                    if (flag) fail("E_DERIVE","duplicate @"+std::string(attribute.text),attribute);
                    flag=true;
                    end_line();
                    continue;
                }
                if (wire) fail("E_DERIVE","duplicate @wire_name",attribute);
                if (attribute.text!="wire_name") fail("E_UNSUPPORTED","unknown field attribute",attribute);
                if (!serialize && !deserialize) fail("E_DERIVE","@wire_name requires @derive(Serialize) or @derive(Deserialize) on the structure",attribute);
                require("(");
                auto key=require(Kind::Text,"@wire_name expects a Text literal");
                wire=blob_literal(key).data.bytes();
                require(")");
                end_line();
            }
            if (at("private") || at("package"))
                fail("E_UNSUPPORTED","private and package fields are not implemented yet",peek());
            bool module_only=take("module");
            if (!module_only) take("public");
            bool mut=take("var");
            auto field=name(); require(":"); auto field_type=type();
            if ((serialize || deserialize) && !wire_names.insert(wire.value_or(std::string(field.text))).second)
                fail("E_DERIVE","duplicate serialized field name",field);
            std::optional<Expr> initializer;
            if (take("=")) initializer=expression().expression;
            end_line();
            out.fields.push_back({std::string(field.text),std::move(field_type),mut,span(field),std::move(wire),std::move(initializer),module_only});
        }
        if (out.fields.empty()) fail("E_SYNTAX","empty structure requires pass",peek());
        require(Kind::Dedent,"expected end of structure");
        return out;
    }
    hir::EnumDefinition enumeration() {
        require("enum"); auto id=name();
        if (builtin_types.contains(id.text)) fail("E_NAME","cannot redeclare a built-in type",id);
        auto generics=generic_parameters();
        require(":"); end_line(); require(Kind::Indent,"expected enum variants");
        hir::EnumDefinition out{std::string(id.text),{},span(id),std::move(generics)};
        while (peek().kind!=Kind::Dedent && peek().kind!=Kind::End) {
            auto token=name();
            hir::VariantDefinition variant{std::string(token.text),{},span(token)};
            if (take("(")) {
                do {
                    auto field=name(); require(":");
                    variant.fields.push_back({std::string(field.text),type(),false,span(field)});
                } while (take(",") && !at(")"));
                require(")");
            }
            end_line(); out.variants.push_back(std::move(variant));
        }
        if (out.variants.empty()) fail("E_SYNTAX","enum requires at least one variant",peek());
        require(Kind::Dedent,"expected end of enum");
        return out;
    }
    hir::AliasDefinition alias_definition() {
        auto marker=peek();
        bool distinct=take("distinct");
        require("type");
        auto id=name();
        if (builtin_types.contains(id.text)) fail("E_NAME","cannot redeclare a built-in type",id);
        auto parameters=generic_parameters();
        require("=");
        hir::AliasDefinition out{std::string(id.text),type(),distinct,{},span(marker),{},std::move(parameters)};
        if (take("where")) {
            if (!distinct) fail("E_SYNTAX","only distinct type declarations can carry a where constraint",tokens_[pos_-1]);
            out.constraint_span=span(tokens_[pos_-1]);
            out.constraint=expression().expression;
        }
        end_line();
        return out;
    }
    hir::InterfaceDefinition interface_definition() {
        auto marker=require("interface"); auto id=name();
        if (builtin_types.contains(id.text)) fail("E_NAME","cannot redeclare a built-in type",id);
        auto generics=generic_parameters();
        hir::InterfaceDefinition out{std::string(id.text),{},{},span(marker),std::move(generics)};
        if (take("extends")) {
            bool grouped=take("(");
            do { out.parents.push_back(interface_ref()); } while (take(",") && !(grouped && at(")")));
            if (grouped) require(")");
        }
        require(":"); end_line(); require(Kind::Indent,"expected interface members");
        while (peek().kind!=Kind::Dedent && peek().kind!=Kind::End) out.methods.push_back(function(true));
        if (out.methods.empty()) fail("E_SYNTAX","interface requires a method signature",peek());
        require(Kind::Dedent,"expected end of interface");
        return out;
    }
    hir::MethodGroup method_group() {
        auto marker=get();
        const bool impl=marker.text=="impl";
        auto generics=generic_parameters(true);
        std::optional<hir::InterfaceRef> interface;
        if (impl) { interface=interface_ref(); require("for"); }
        hir::MethodGroup out{type(),std::move(interface),{},span(marker),std::move(generics)};
        require(":"); end_line(); require(Kind::Indent,"expected method declarations");
        while (peek().kind!=Kind::Dedent && peek().kind!=Kind::End) {
            const bool marked=!impl && take("public");
            out.methods.push_back(function());
            out.methods.back().explicitly_public=marked;
        }
        if (out.methods.empty()) fail("E_SYNTAX","method group requires a method declaration",peek());
        require(Kind::Dedent,"expected end of method declarations");
        return out;
    }
public:
    Parser(std::string_view source,std::string file,Limits limits,bool interactive=false)
        :file_(std::move(file)),limits_(limits),tokens_(lex(source,file_,limits,interactive)),interactive_(interactive) {}
    void index_names(CellInput& cell) const {
        auto scope=lambda_scopes_.begin();
        std::map<std::string_view,std::size_t> hidden_until;
        for (std::size_t i=0;i<tokens_.size();++i) {
            const auto& token=tokens_[i];
            if (scope!=lambda_scopes_.end() && scope->start==i) {
                // A nested parameter must not shorten its outer namesake's scope.
                auto& end=hidden_until[token.text];
                end=std::max(end,scope->end);
                ++scope;
            }
            if (token.kind!=Kind::Name) continue;
            if (i && tokens_[i-1].kind==Kind::Symbol && tokens_[i-1].text==".") continue;
            auto hidden=hidden_until.find(token.text);
            if (hidden!=hidden_until.end() && i<hidden->second) continue;
            cell.identifiers.insert_or_assign(std::string(token.text),token.begin);
        }
        cell.indexed=true;
    }
    Value standalone_blob() {
        auto token=get();
        if (token.kind!=Kind::Text && token.kind!=Kind::Bytes && token.kind!=Kind::Char) fail("E_LITERAL","expected Text/Bytes/Char literal",token);
        auto value=blob_literal(token);
        end_line();
        require(Kind::End,"unexpected trailing literal input");
        return value;
    }
    hir::LoadPolicy load_policy() {
        using Policy=hir::LoadPolicy;
        require("("); require("LoadPolicy"); require(".");
        auto mode=name();
        Policy policy{Policy::Kind::OneShot};
        if (mode.text=="Hot") policy.kind=Policy::Kind::Hot;
        else if (mode.text=="Cold") {
            policy.kind=Policy::Kind::Cold;
            require("("); require("idle"); require("="); require("Duration"); require(".");
            auto unit=name();
            if (unit.text!="seconds" && unit.text!="milliseconds")
                fail("E_LOAD","idle duration expects seconds or milliseconds",unit);
            require("(");
            auto count=require(Kind::Number,"expected nonnegative integer for idle duration");
            auto value=numeric::parse_integer(count.text,65,span(count)).bits.getLimitedValue();
            const uint64_t scale=unit.text=="seconds"?1000:1;
            if (value>INT64_MAX/scale) fail("E_LOAD","idle duration exceeds signed 64-bit milliseconds",count);
            policy.idle_ms=static_cast<int64_t>(value*scale);
            require(")"); require(")");
        } else if (mode.text!="OneShot") fail("E_LOAD","expected LoadPolicy.OneShot, Cold or Hot",mode);
        require(")");
        return policy;
    }
    void run(hir::Program& out,SourceUnit* unit=nullptr) {
        struct PendingHeader {
            std::size_t index;
            std::vector<HeaderField> options;
            std::optional<std::string> magic;
            bool exported,length_prefix;
        };
        std::vector<PendingHeader> headers;
        bool beginning=true;
        while (peek().kind!=Kind::End) {
            if (peek().kind==Kind::Indent) fail("E_SYNTAX","unexpected top-level indentation",peek());
            if (unit && !interactive_ && at("module") && peek(1).kind==Kind::Name && !reserved.contains(peek(1).text)) {
                auto marker=get();
                if (!beginning) fail("E_MODULE","module header must appear once at the beginning of the file",marker);
                unit->module=path(name());
                end_line();
                beginning=false;
                continue;
            }
            beginning=false;
            if (unit && (at("import") || at("from"))) {
                read_import(*unit);
                continue;
            }
            std::optional<Span> entry;
            bool test=false;
            std::optional<std::string> binary_magic;
            bool binary=false,length_prefix=false,serialize=false,deserialize=false,strict_deserialize=false,noncopyable=false,resource=false;
            std::optional<hir::LoadPolicy> load;
            auto begin=peek().begin;
            while (take("@")) {
                auto marker=tokens_[pos_-1];
                auto attr=name();
                if (attr.text=="load") {
                    if (load) fail("E_LOAD","duplicate @load policy",attr);
                    load=load_policy();
                } else if (attr.text=="resource") {
                    if (resource) fail("E_ATTRIBUTE","duplicate @resource",attr);
                    resource=true;
                } else if (attr.text=="noncopyable") {
                    if (noncopyable) fail("E_ATTRIBUTE","duplicate @noncopyable",attr);
                    noncopyable=true;
                } else if (attr.text=="magic") {
                    if (binary_magic) fail("E_DERIVE","duplicate @magic",attr);
                    require("(");
                    auto literal=require(Kind::Bytes,"@magic expects a Bytes literal");
                    binary_magic=blob_literal(literal).data.bytes();
                    if (binary_magic->empty()) fail("E_DERIVE","@magic must not be empty",literal);
                    require(")");
                } else if (attr.text=="derive") {
                    require("(");
                    do {
                        auto trait=name();
                        if (trait.text=="LengthPrefix") {
                            if (length_prefix) fail("E_DERIVE","duplicate @derive trait",trait);
                            length_prefix=true;
                            continue;
                        }
                        if (trait.text=="BinaryHeader") {
                            if (binary) fail("E_DERIVE","duplicate @derive trait",trait);
                            binary=true;
                            continue;
                        }
                        if (trait.text!="Serialize" && trait.text!="Deserialize" && trait.text!="StrictDeserialize")
                            fail("E_UNSUPPORTED","unsupported derivation",trait);
                        auto& enabled=trait.text=="Serialize"?serialize:deserialize;
                        if (trait.text!="Serialize" && deserialize && strict_deserialize!=(trait.text=="StrictDeserialize"))
                            fail("E_DERIVE","choose either Deserialize or StrictDeserialize for this structure",trait);
                        if (enabled) fail("E_DERIVE","duplicate @derive trait",trait);
                        if (trait.text=="StrictDeserialize") strict_deserialize=true;
                        enabled=true;
                    } while (take(","));
                    require(")");
                } else if (attr.text=="test") {
                    if (test) fail("E_TEST","duplicate @test",attr);
                    if (interactive_) fail("E_TEST","declare tests in a source file",attr);
                    test=true;
                } else if (attr.text=="entry") {
                    if (entry) fail("E_ENTRY","duplicate @entry",attr);
                    entry=Span{file_,marker.begin,attr.end};
                } else fail("E_UNSUPPORTED","attribute is not implemented",attr);
                end_line();
                if (interactive_ && peek().kind==Kind::End) throw IncompleteInput{};
            }
            bool exported=false,visibility=false;
            if (unit && !interactive_ && (at("public") || at("module") || at("private"))) {
                auto marker=get();
                exported=marker.text=="public";
                visibility=true;
            }
            if (test && (entry || !at("function")))
                fail("E_TEST","@test requires a top-level function without @entry",peek());
            if (load && !at("function")) fail("E_LOAD","@load requires a top-level function",peek());
            if (entry && !at("function")) fail("E_ENTRY","@entry must decorate a top-level function",peek());
            auto append=[&](auto& declarations,auto def) {
                if (exported) unit->exported.insert(def.name);
                declarations.push_back(std::move(def));
            };
            binary |= length_prefix;
            if (binary_magic && !binary) fail("E_DERIVE","@magic requires @derive(BinaryHeader)",peek());
            if ((binary || serialize || deserialize) && !at("struct")) fail("E_DERIVE","@derive requires a structure",peek());
            if (resource && !at("struct")) fail("E_ATTRIBUTE","@resource requires a structure",peek());
            if (noncopyable && !at("struct")) fail("E_ATTRIBUTE","@noncopyable requires a structure",peek());
            if (at("const") && peek(1).kind==Kind::Name && !reserved.contains(peek(1).text)) {
                auto marker=get();
                auto id=name();
                std::optional<Type> annotation;
                if (take(":")) annotation=type();
                require("=");
                hir::Constant decl{std::string(id.text),std::move(annotation),{},span(id)};
                if (starts_value_block()) {
                    decl.block=value_block(id,hir::MatchMode::Val);
                    decl.block->name="<constant result>";
                } else {
                    decl.initializer=expression().expression;
                    end_line();
                }
                auto last=pos_-1;
                while (tokens_[last].kind==Kind::Dedent || tokens_[last].kind==Kind::Newline) --last;
                decl.source_extent=Span{file_,marker.begin,tokens_[last].end};
                append(out.constants,std::move(decl));
            }
            else if (at("struct")) {
                std::vector<HeaderField> options;
                auto decl=structure(serialize,deserialize,binary?&options:nullptr);
                decl.strict_deserialize=strict_deserialize;
                decl.noncopyable=noncopyable || resource;
                decl.resource=resource;
                if (binary) headers.push_back({out.structures.size(),std::move(options),std::move(binary_magic),exported,length_prefix});
                append(out.structures,std::move(decl));
            }
            else if (at("enum")) append(out.enums,enumeration());
            else if (at("function")) {
                auto marker=peek();
                auto def=function();
                if (test) {
                    if (!def.parameters.empty() || !def.generic_parameters.empty() || def.result!=Type::unit())
                        fail("E_TEST","@test requires a nongeneric function with no arguments returning Unit",marker);
                    if (unit) unit->tests.push_back(def.name);
                }
                if ((entry || load || test) && def.source_extent) def.source_extent->begin=begin;
                def.load_policy=load;
                def.entry_attribute=std::move(entry);
                append(out.functions,std::move(def));
            }
            else if (at("type") || at("distinct")) append(out.aliases,alias_definition());
            else if (at("interface")) append(out.interfaces,interface_definition());
            else if (visibility) fail("E_MODULE","visibility here requires a named declaration",peek());
            else if (at("impl") || at("extend")) out.method_groups.push_back(method_group());
            else {
                if (at("module") || at("import") || at("from") || at("init") || at("deinit") ||
                    at("public") || at("package") || at("private"))
                    fail("E_UNSUPPORTED","declaration is not implemented at file scope",peek());
                auto start=peek();
                if (auto stmt=statement()) out.script_body.push_back(std::move(*stmt));
                if (!out.script_span) out.script_span=Span{file_,start.begin,tokens_[pos_-1].end};
                else out.script_span->end=tokens_[pos_-1].end;
            }
        }
        out.array_lengths=std::move(array_lengths_);
        // Resolve selected imports after the entire file has been read. The
        // generated calls need the original member name even for an alias.
        std::map<std::string,Import> selected;
        if (unit && !headers.empty()) for (const auto& import:unit->imports)
            if (import.member) selected.emplace(import.local.text,import);
        std::unordered_set<std::string_view> source_names;
        if (!headers.empty()) for (const auto& token:tokens_)
            if (token.kind==Kind::Name) source_names.insert(token.text);
        std::map<std::string,std::string,std::less<>> qualifiers;
        std::map<std::string,std::uint64_t> row_widths;
        for (const auto& pending:headers) {
            const auto& decl=out.structures.at(pending.index);
            if (!pending.magic)
                if (auto size=hir::integer_row_width(decl,pending.options)) row_widths.emplace(decl.name,size);
        }
        for (auto& pending:headers) {
            auto& decl=out.structures.at(pending.index);
            auto resolve=[&](const std::string& ty) -> std::string {
                auto it=selected.find(ty);
                if (it==selected.end()) return ty;
                const auto& import=it->second;
                // Keep the private qualifier out of the user's identifier space.
                auto key="binary_import_"+ty;
                while (source_names.contains(key)) key+="_";
                auto [q,added]=qualifiers.emplace(key,"<binary:"+ty+">");
                if (added) unit->imports.push_back({import.module,{}, {q->second,import.local.span}});
                return key+"."+import.member->text;
            };
            std::string reader;
            const bool framed=std::any_of(pending.options.begin(),pending.options.end(),
                                          [](const auto& opt){return opt.body_length || opt.frame_length;});
            if (framed && pending.length_prefix)
                throw Diagnostic("E_DERIVE","choose a length field or LengthPrefix",decl.span);
            if (pending.length_prefix || framed) {
                if (!unit) throw Diagnostic("E_DERIVE","frame decoding requires module resolution",decl.span);
                reader="binary_length_reader";
                while (source_names.contains(reader)) reader+="_";
                auto [q,added]=qualifiers.emplace(reader,"<length-prefix>");
                if (added) unit->imports.push_back({{"std.reader",decl.span},{},{q->second,decl.span}});
            }
            auto source=binary_header_source(decl,pending.options,pending.magic,out.enums,resolve,reader,
                                             row_widths,source_names);
            decl.header_layout=std::make_shared<const hir::HeaderLayout>(
                std::move(pending.options),pending.magic?pending.magic->size():0);
            hir::Program generated;
            Parser parser(source,file_,limits_);
            // Use the declaring module for name lookup and anchor generated
            // expressions at the structure instead of synthetic offsets.
            for (std::size_t j=0;j<parser.tokens_.size();++j) {
                auto& token=parser.tokens_[j];
                token.begin=decl.span.begin;
                token.end=decl.span.begin;
                if (qualifiers.empty() || token.kind!=Kind::Name || j+1==parser.tokens_.size() ||
                    parser.tokens_[j+1].text!=".") continue;
                if (auto q=qualifiers.find(token.text);q!=qualifiers.end()) token.text=q->second;
            }
            parser.generated_header_=&decl;
            parser.run(generated);
            auto append=[&](auto& declarations,auto& def) {
                if (pending.exported) unit->exported.insert(def.name);
                def.span=decl.span;
                declarations.push_back(std::move(def));
            };
            for (auto& error:generated.enums) append(out.enums,error);
            for (auto& def:generated.functions) {
                def.source_extent.reset();
                def.infer_header_limits=framed && def.name=="decoder_"+decl.name && def.parameter_defaults.empty();
                append(out.functions,def);
            }
        }
        if (unit) unit->map_literal=map_literal_;
    }
private:
    void read_import(SourceUnit& unit) {
        const bool selected=take("from");
        if (!selected) require("import");
        auto module=path(name());
        auto append=[&](std::optional<SourceName> member,SourceName local) {
            if (builtin_types.contains(local.text)) throw Diagnostic("E_IMPORT","import alias conflicts with a core type",local.span);
            unit.imports.push_back({module,std::move(member),std::move(local)});
        };
        if (selected) {
            require("import");
            bool grouped=take("(");
            do {
                auto token=name();
                SourceName member{std::string(token.text),span(token)};
                if (take("as")) token=name();
                append(std::move(member),{std::string(token.text),span(token)});
            } while (take(",") && !(grouped && at(")")));
            if (grouped) require(")");
        } else if (take("as")) {
            auto local=name();
            append({}, {std::string(local.text),span(local)});
        } else {
            auto local=module.text.substr(module.text.find_last_of('.')+1);
            auto site=module.span;
            site.begin=site.end-local.size();
            append({}, {std::move(local),std::move(site)});
        }
        end_line();
    }
};
} // namespace

std::string documentation(std::string_view source,std::size_t begin) {
    std::string result;
    std::vector<std::string_view> comments;
    auto line=source.rfind('\n',begin);
    while (line!=source.npos && line>0) {
        auto previous=source.rfind('\n',line-1);
        auto start=previous==source.npos?0:previous+1;
        auto comment=source.substr(start,line-start);
        auto marker=comment.find_first_not_of(' ');
        if (marker==comment.npos || !comment.substr(marker).starts_with("##")) break;
        comment.remove_prefix(marker+2);
        if (comment.starts_with(" ")) comment.remove_prefix(1);
        if (comment.ends_with("\r")) comment.remove_suffix(1);
        comments.push_back(comment);
        line=previous;
    }
    for (auto it=comments.rbegin();it!=comments.rend();++it) {
        if (it!=comments.rbegin()) result+='\n';
        result+=*it;
    }
    return result;
}

static std::string documented_source(std::string_view source,std::size_t begin,std::size_t end) {
    std::string result(source.substr(begin,end-begin));
    auto docs=documentation(source,begin);
    if (!docs.empty()) result+='\n'+docs;
    return result;
}

static std::string signature_at(std::string_view source,const Span& site,
                                const std::vector<Token>& tokens,std::vector<Token>::const_iterator last,
                                std::string_view resolved={}) {
    const auto begin=site.begin;
    if (last==tokens.end() || begin>=last->begin)
        throw Diagnostic("E_REPL_COMMAND","signature is unavailable",site);
    std::string result(resolved.empty()?source.substr(begin,last->begin-begin):resolved);
    // Only the leading clause lines belong to the contract. Logical newlines
    // preserve grouped expressions and exclude comments between clauses.
    auto it=last+1;
    if (it!=tokens.end() && it->kind==Kind::Indent) ++it;
    while (it!=tokens.end() && it->kind==Kind::Name &&
           (it->text=="requires" || it->text=="ensures" || (resolved.empty() && it->text=="effects"))) {
        const auto start=it->begin;
        while (it!=tokens.end() && it->kind!=Kind::Newline) ++it;
        result+="\n    ";
        result+=source.substr(start,(it-1)->end-start);
        if (it!=tokens.end()) ++it;
    }
    return result;
}

std::map<std::size_t,std::string> describe_functions(std::string_view source,const std::vector<Span>& sites) {
    std::map<std::size_t,std::string> result;
    if (sites.empty()) return result;
    const auto tokens=lex(source,sites.front().file,local_input);
    for (const auto& site:sites) {
        auto first=std::lower_bound(tokens.begin(),tokens.end(),site.begin,
            [](const Token& token,std::size_t offset){return token.begin<offset;});
        auto last=std::find_if(first,tokens.end(),[](const Token& token){return token.kind==Kind::Newline;});
        auto signature=signature_at(source,site,tokens,last);
        auto docs=documentation(source,site.begin);
        if (!docs.empty()) signature+='\n'+docs;
        result.emplace(site.begin,std::move(signature));
    }
    return result;
}

std::map<std::size_t,std::string> method_signatures(std::string_view source,const hir::Program& program) {
    std::map<std::size_t,std::string> result;
    if (program.method_groups.empty() && program.interfaces.empty()) return result;
    const auto& file=program.method_groups.empty()?program.interfaces.front().span.file:program.method_groups.front().span.file;
    const auto tokens=lex(source,file,local_input);
    // Each group collection is in source order in the unlinked parser output.
    auto collect=[&](const auto& groups) {
        auto line=tokens.begin();
        for (const auto& group:groups) {
            for (const auto& method:group.methods) {
                line=std::find_if(line,tokens.end(),[&](const Token& token) {
                    return token.begin>=method.span.begin && token.kind==Kind::Newline;
                });
                result.emplace(method.span.begin,signature_at(source,method.span,tokens,line));
            }
        }
    };
    collect(program.method_groups);
    collect(program.interfaces);
    return result;
}

static std::string describe_header(std::string_view source,const Span& site,
                                   std::string_view resolved={},bool contracts=false) {
    auto begin=site.begin;
    auto tokens=lex(source,site.file,local_input);
    auto last=std::find_if(tokens.begin(),tokens.end(),[&](const Token& token) {
        return token.begin>=begin && token.kind==Kind::Newline;
    });
    if (last==tokens.end() || begin>=last->begin)
        throw Diagnostic("E_REPL_COMMAND","signature is unavailable",site);
    if (!contracts) return documented_source(source,begin,last->begin);
    auto result=signature_at(source,site,tokens,last,resolved);
    auto docs=documentation(source,begin);
    if (!docs.empty()) result+='\n'+docs;
    return result;
}

std::string describe_function(std::string_view source,const hir::Definition& function) {
    return describe_header(source,function.span,{},true);
}

std::string describe_requirement(std::string_view source,const Span& site,std::string_view resolved) {
    return describe_header(source,site,resolved,true);
}

std::string describe_alias(std::string_view source,const hir::AliasDefinition& alias) {
    return describe_header(source,alias.span);
}

std::string describe_constant(std::string_view source,const hir::Constant& constant) {
    auto& extent=constant.source_extent;
    if (!extent || extent->begin>=extent->end || extent->end>source.size())
        throw Diagnostic("E_REPL_COMMAND","constant declaration is unavailable",constant.span);
    return documented_source(source,extent->begin,extent->end);
}

Value parse_blob_literal(std::string_view source,std::string file,Limits limits) {
    return Parser(source,std::move(file),limits).standalone_blob();
}
hir::Program parse(std::string_view source,std::string file,Limits limits) {
    return compiler_stack::run([&] {
        hir::Program out;
        Parser(source,file,limits).run(out);
        return out;
    });
}
SourceUnit parse_source_unit(std::string_view source,std::string file,Limits limits) {
    return compiler_stack::run([&] {
        SourceUnit out;
        Parser(source,file,limits).run(out.program,&out);
        return out;
    });
}
// Walk one postfix chain backwards from the member dot. The lexer has
// already validated nesting, so strings and nested calls stay indivisible.
static std::string_view completion_receiver(std::string_view source,
                                            const std::vector<Token>& tokens,std::size_t dot) {
    auto i=dot;
    while (i) {
        const auto& t=tokens[i-1];
        if (t.kind==Kind::Symbol && (t.text=="?" || t.text=="::" || t.text==".")) {--i;continue;}
        if (t.kind==Kind::Name && (!reserved.contains(t.text) || t.text=="record")) {
            --i;
            if (i && tokens[i-1].text==".") continue;
            break;
        }
        if (t.kind==Kind::Text || t.kind==Kind::Bytes || t.kind==Kind::Char ||
            t.kind==Kind::Number || t.kind==Kind::FloatNumber) {--i;break;}
        if (t.kind==Kind::FormatEnd) {
            unsigned depth=1;
            --i;
            while (i && depth) {
                auto k=tokens[--i].kind;
                if (k==Kind::FormatEnd) ++depth;
                if (k==Kind::FormatStart) --depth;
            }
            break;
        }
        if (t.kind!=Kind::Symbol || (t.text!=")" && t.text!="]" && t.text!="}")) break;
        unsigned depth=1;
        --i;
        while (i && depth) {
            const auto& part=tokens[--i];
            if (part.kind!=Kind::Symbol) continue;
            if (part.text==")" || part.text=="]" || part.text=="}") ++depth;
            if (part.text=="(" || part.text=="[" || part.text=="{") --depth;
        }
        if (t.text=="}") break;
    }
    return source.substr(tokens[i].begin,tokens[dot].begin-tokens[i].begin);
}

bool completion_site(std::string_view source,std::vector<std::string>& locals,
                     std::vector<std::size_t>& readers,const hir::Program& declarations,std::string_view* receiver) {
    if (receiver) *receiver={};
    // A sentinel is tokenized only at a code position. Comments consume it
    // and an open quoted literal either suspends the lexer or diagnoses.
    auto probe=std::string(source)+"_";
    try {
        auto tokens=lex(probe,"<completion>",local_input,true);
        std::vector<std::pair<std::size_t,std::size_t>> scopes;
        std::vector<std::string> parameters;
        std::vector<std::string> pending_bindings;
        bool pending_reader=false;
        std::vector<std::size_t> reader_parameters;
        readers.clear();
        bool header=false;
        for (std::size_t i=0;i<tokens.size();++i) {
            const auto& token=tokens[i];
            if (token.kind==Kind::Name && token.end==probe.size()) {
                if (receiver && i && tokens[i-1].text==".")
                    *receiver=completion_receiver(source,tokens,i-1);
                return true;
            }
            if (token.kind==Kind::Indent) {
                scopes.emplace_back(locals.size(),readers.size());
                if (pending_reader) readers.push_back(locals.size());
                locals.insert(locals.end(),pending_bindings.begin(),pending_bindings.end());
                pending_bindings.clear();
                pending_reader=false;
                for (auto position:reader_parameters) readers.push_back(locals.size()+position);
                reader_parameters.clear();
                locals.insert(locals.end(),parameters.begin(),parameters.end());
                parameters.clear();
            } else if (token.kind==Kind::Dedent && !scopes.empty()) {
                locals.resize(scopes.back().first);
                readers.resize(scopes.back().second);
                scopes.pop_back();
            } else if (token.kind==Kind::Newline) header=false;
            else if (token.kind==Kind::Name) {
                if (token.text=="function") header=true;
                if (token.text=="val" && i && tokens[i-1].text=="with") {
                    // Consume the binding pattern once, even when '=' is missing.
                    // Otherwise each nested "with val" rescans the same suffix
                    // and registers the same names again. Leave the cursor token
                    // for the outer loop, including in an unfinished pattern.
                    const auto first=i+1;
                    auto end=first;
                    while (end<tokens.size() && tokens[end].kind!=Kind::Newline &&
                           tokens[end].text!="=" && tokens[end].end!=probe.size())
                        ++end;
                    i=end-1;
                    if (end==tokens.size() || tokens[end].text!="=") continue;
                    i=end;
                    const auto previous=pending_bindings.size();
                    for (auto j=first;j<end;++j)
                        if (tokens[j].kind==Kind::Name && tokens[j].text!="_")
                            pending_bindings.emplace_back(tokens[j].text);
                    // Only offer next() for known input sources. Context can
                    // provide arbitrary values, including tuples of bindings.
                    if (end==first+1 && pending_bindings.size()>previous && end+1<tokens.size()) {
                        auto factory=tokens[end+1].text;
                        pending_reader=factory=="enumerate" || ((factory=="files" || factory=="stdin") &&
                            end+3<tokens.size() && tokens[end+2].text=="." &&
                            (tokens[end+3].text=="lines" || tokens[end+3].text=="chunks" ||
                             tokens[end+3].text=="text_chunks"));
                        for (const auto& f:declarations.functions) if (f.name==factory) {
                            const auto& t=f.result;
                            pending_reader=t.returns_reader() || t.nominal=="Reader" ||
                                (t.nominal=="Result" && !t.type_arguments.empty() && t.type_arguments[0].nominal=="Reader");
                        }
                    }
                }
                else if (i && (tokens[i-1].text=="val" || tokens[i-1].text=="var" || tokens[i-1].text=="function"))
                    locals.emplace_back(token.text);
                if (header && i+1<tokens.size() && tokens[i+1].text==":" && i &&
                    (tokens[i-1].text=="(" || tokens[i-1].text=="," || tokens[i-1].text=="borrow" ||
                     tokens[i-1].text=="inout" || tokens[i-1].text=="take" || tokens[i-1].text=="share")) {
                    if (tokens[i-1].text=="inout" && i+2<tokens.size() && tokens[i+2].text=="Reader")
                        reader_parameters.push_back(parameters.size());
                    parameters.emplace_back(token.text);
                }
            }
        }
    } catch (const Diagnostic&) {}
    return false;
}
CellInput parse_cell(std::string_view source,std::string file,Limits limits) {
    return compiler_stack::run([&] {
        CellInput input;
        try {
            Parser parser(source,file,limits,true);
            parser.run(input.program,&input);
            parser.index_names(input);
            input.complete=true;
        } catch (const IncompleteInput&) {
            // Already completed top-level units remain available for contextual
            // validation. An open unit never enters the program.
        }
        return input;
    });
}
} // namespace lang::frontend
