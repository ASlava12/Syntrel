#include "../src/link_snapshot.hpp"
#include "../src/report_pipe.hpp"
#include <llvm/ADT/SmallString.h>
#include <llvm/Support/FileSystem.h>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace fs=std::filesystem;
using lang::LinkSnapshot;
namespace {
void require(bool ok,const char* message) {
    if (!ok) throw std::runtime_error(message);
}
struct Temporary {
    fs::path path;
    ~Temporary() {std::error_code ec;fs::remove_all(path,ec);}
};
void write(const fs::path& path,const std::string& data) {
    std::ofstream out(path,std::ios::binary);
    out<<data;
    out.close();
    require(bool(out),"write failed");
}
void pipe_test() {
    // Transfer more than the kernel pipe can hold, both at the retention
    // boundary and beyond it. Always consume all bytes before dropping data.
    for (auto size:{LinkSnapshot::limit,LinkSnapshot::limit*4}) {
        lang::detail::ReportPipe report;
        require(report.open(),"cannot create report pipe");
        std::string bytes(size,'x');
        bytes.front()='a';
        bytes.back()='z';
        write(report.path(),bytes);
        report.finish();
        require(report.size()==size,"report pipe lost data");
        if (size==LinkSnapshot::limit) require(report.data()==bytes,"report pipe changed data");
        else require(report.data().empty(),"oversized report retained a partial dependency list");
    }
    lang::detail::ReportPipe lingering;
    require(lingering.open(),"cannot create second report pipe");
    std::ofstream extra(lingering.path(),std::ios::binary);
    extra<<"incomplete"<<std::flush;
    require(bool(extra),"cannot preserve inherited writer");
    lingering.finish();
    require(!lingering.size() && lingering.data().empty(),"missing EOF was accepted");
}
void test() {
    llvm::SmallString<256> unique;
    if (auto ec=llvm::sys::fs::createUniqueDirectory("link-test",unique)) throw std::runtime_error(ec.message());
    Temporary tmp{unique.str().str()};
    auto report=tmp.path/"report",executable=tmp.path/"app",object=tmp.path/"program.o";
    auto library=tmp.path/"some library.a",missing=tmp.path/"missing",tool=tmp.path/"driver";
    write(executable,"abcd");
    fs::permissions(executable,fs::perms::owner_exec,fs::perm_options::add);
    write(library,"abcd");
    write(tool,"tool");
    auto capture=[&](const std::string& data) {
        write(report,data);
        return LinkSnapshot::capture(report,object,executable,{tool.string()});
    };
    auto record=[](char kind,const std::string& name){return std::string(1,kind)+name+'\0';};
    auto inputs=record(0,"ld")+record(16,object.string())+record(16,library.string())+record(17,missing.string());
    auto output=record(64,executable.string());
    auto apple=inputs+output;
    require(!capture(inputs),"record-aligned prefix accepted without output");
    require(!capture(inputs+record(64,"wrong")),"unrelated output accepted");
    require(!capture(apple+record(16,library.string())),"records after the output were ignored");
    require(!LinkSnapshot::capture_data(apple+std::string(LinkSnapshot::limit,'x'),object,executable,{}),
            "oversized memory report accepted");
    std::string continuation=" \\\n  ";
    auto bfd="app:"+continuation+object.string()+continuation+library.string()+"\n\n"+library.string()+":\n";
    std::string escaped;
    for (char c:library.string()) {
        if (c==' ') escaped+='\\';
        escaped+=c;
    }
    auto lld="app: "+object.string()+" "+escaped+"\n";
    for (const auto& data:{apple,bfd,lld}) {
        auto receipt=capture(data);
        require(receipt && receipt->matches(executable),"valid link report rejected");
        auto replacement=tmp.path/"replacement";
        write(replacement,"efgh");
        fs::rename(replacement,library);
        require(!receipt->matches(executable),"library replacement missed");
    }
    auto many=inputs;
    std::string common=tmp.path.string()+"/"+std::string(165,'a')+"/";
    fs::create_directory(common);
    common+=std::string(125,'b');
    for (unsigned i=0;i<128;++i) many+=record(17,common+std::to_string(i));
    many+=output;
    auto compact=capture(many);
    require(compact && compact->matches(executable) && compact->charge()<many.size()/4,
            "shared SDK paths were not compacted");
    write(common+"68","now present");
    require(!compact->matches(executable),"compressed missing input was not checked");
    compact->paths.resize(1);
    require(!compact->matches(executable),"truncated prefix length accepted");
    compact->paths=std::string(3,'\xff');
    compact->paths.back()='\0';
    require(!compact->matches(executable),"out of range prefix accepted");
    auto member=inputs+record(16,"test-in-memory-member.o")+output;
    require(!capture(member),"missing standalone input was silently ignored");
    auto streamed=LinkSnapshot::capture(report,object,executable,{tool.string()},{"test-in-memory-member.o"});
    require(streamed && streamed->matches(executable),"verified member was treated as a standalone file");
    write(library,"changed archive");
    require(!streamed->matches(executable),"archive replacement missed for streamed link");
    auto receipt=capture(apple);
    write(missing,"now present");
    require(!receipt->matches(executable),"new library at previously absent path missed");
    fs::remove(missing);
    receipt=capture(apple);
    write(tool,"new driver");
    require(!receipt->matches(executable),"driver change missed");
    require(!capture(apple.substr(0,apple.size()-1)),"truncated binary report");
    require(!capture(apple+record(99,"unknown")),"unknown binary record");
    require(!capture("app: /unrelated.o\n"),"missing generated object");
    require(!capture(std::string(LinkSnapshot::limit+1,'x')),"oversized report");
}
}
int main() {
    try {pipe_test();test();}
    catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
