#include "lang/native.hpp"
#include "lang/numeric.hpp"
#include <iostream>
#include <stdexcept>
#include <functional>
#include <limits>

using namespace lang;
namespace {
std::size_t checks;
void check(bool ok,const char* what) {++checks;if (!ok) throw std::runtime_error(what);}
void rejects(std::string_view code,const std::function<void()>& f) {
    ++checks;
    try {f();}
    catch (const Diagnostic& e) {
        if (e.code==code) return;
        throw std::runtime_error("expected "+std::string(code)+", got "+e.code+": "+e.what());
    }
    throw std::runtime_error("missing "+std::string(code));
}
NativeEntry echo(const Type& type,std::uint64_t minimum=8) {
    NativeEntry e{"echo",{}, {type},type,minimum,minimum,{}};
    e.list_runtime=true;return e;
}
Value u8(std::uint8_t n){return Value::integer(Type::natural(8),llvm::APInt(8,n));}
void wire() {
    auto type=Type::list(Type::natural(8));
    auto value=Value::list(type,{u8(1),u8(255),u8(0)});
    auto entry=echo(type);
    auto packed=pack_arguments(entry,{value});
    check(packed==std::vector<std::uint8_t>{3,0,0,0,0,0,0,0,1,255,0},"little endian count then slots");
    check(value.resources().wire_bytes==packed.size() && unpack_result(entry,packed)==value,"roundtrip and cached size");
    auto capacity=native_result_capacity(entry,128,128,128,128,3,1024);
    auto pair=echo(Type::tuple({Type::text(),Type::bytes()}),16);
    check(native_result_capacity(pair,128,128,maximum_blob_bytes,UINT64_MAX,0,0)==UINT64_MAX,
          "capacity saturates for large text and byte payloads");
    check(native_result_capacity(pair,128,128,maximum_blob_bytes,64,0,0)==80,
          "explicit live quota still bounds result capacity");
    check(capacity==11,"bounded scalar-list capacity");
    packed.resize(capacity+10,0xd7);
    check(unpack_result(entry,packed)==value,"capacity suffix ignored");
    check(native_result_capacity(entry,128,128,128,128,0,32)==8,"empty shape capacity");
    check(pack_arguments(entry,{Value::list(type,{})})==std::vector<std::uint8_t>(8),"canonical empty");
    rejects("E_INTERNAL",[&]{unpack_result(entry,std::vector<std::uint8_t>{1,0,0,0,0,0,0,0});});
    rejects("E_INTERNAL",[&]{unpack_result(entry,std::vector<std::uint8_t>(8,255));});
    rejects("E_INTERNAL",[&]{unpack_result(entry,std::vector<std::uint8_t>(7));});
    rejects("E_LIMIT",[&]{pack_arguments(entry,{value},10);});
    rejects("E_LIMIT",[&]{native_result_capacity(entry,128,128,128,128,maximum_list_elements+1,1024);});
}
void nested() {
    auto element=Type::tuple({Type::big_integer(),Type::text(),Type::option(Type::list(Type::unit()))});
    auto type=Type::list(element);
    auto units=Value::list(Type::list(Type::unit()),{Value::unit(),Value::unit()});
    auto first=Value::tuple({numeric::parse_integer("-100000000000000000000"),
        Value::blob(Type::text(),"😀"),Value::variant(element.elements[2],1,{units})});
    auto second=Value::tuple({numeric::parse_integer("0"),Value::blob(Type::text(),""),Value::variant(element.elements[2],0,{})});
    auto value=Value::list(type,{first,second});
    auto entry=echo(type);
    auto packed=pack_arguments(entry,{value});
    check(packed.size()==value.resources().wire_bytes && unpack_result(entry,packed)==value,"nested active variants, BigInt, Unicode and Unit");
    auto r=value.resources();
    check(native_result_capacity(entry,128,r.bigint,1024,r.blob,r.max_list,r.list)>=packed.size(),"logical independent resource bound contains actual wire");
    check(type.list_leaves()==1 && type.blob_leaves()==0 && type.bigint_leaves()==0,"physical leaves stop at List");
    auto wrapper=Value::tuple({value,value});
    auto tuple=echo(wrapper.type,16);
    check(unpack_result(tuple,pack_arguments(tuple,{wrapper}))==wrapper && wrapper.type.list_leaves()==2,"multiple list occurrences");
    auto empty_array=Value::array(Type::array(type,0),{});
    check(empty_array.type.list_leaves()==0 && empty_array.resources().wire_bytes==1,"empty array carries no List leaf");
    for (std::size_t size=0;size<packed.size();++size)
        rejects("E_INTERNAL",[&]{unpack_result(entry,std::span(packed).first(size));});
}
void bounded_shared_graph() {
    auto v=Value::unit();
    for (unsigned i=0;i<61;++i) v=Value::list(Type::list(v.type),{v,v});
    check(v.well_formed() && v.resources().wire_bytes==SIZE_MAX,"shared DAG size saturates without expanding");
    auto entry=echo(v.type);
    rejects("E_LIMIT",[&]{pack_arguments(entry,{v});});
}
}
int main() {
    try {wire();nested();bounded_shared_graph();std::cout<<"List wire: "<<checks<<" checks, 0 failures\n";}
    catch (const std::exception& e){std::cerr<<"FAILED: "<<e.what()<<'\n';return 1;}
}
