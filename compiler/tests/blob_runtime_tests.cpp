#include "../runtime/blob_storage.hpp"
#include "lang/blob_runtime.h"
#include "lang/utf8.hpp"
#include "lang/sequence.hpp"
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <tuple>
#include <limits>
namespace {
std::size_t checks{};
void check(bool ok,const char* message) {++checks;if (!ok) throw std::runtime_error(message);}
using Context=std::unique_ptr<new_lang_blob_context,decltype(&new_lang_blob_context_destroy)>;
Context context(uint64_t bytes,uint64_t live) {return {new_lang_blob_context_create(bytes,live),new_lang_blob_context_destroy};}
new_lang_blob* make(new_lang_blob_context* c,std::string_view value,bool text=false) {
    return new_lang_blob_from_bytes(c,reinterpret_cast<const uint8_t*>(value.data()),value.size(),text);
}
void unicode() {
    for (unsigned length=0;length<=64;++length) {
        std::string prefix(length,'x');
        if (length) prefix[length/2]='\0';
        for (auto tail:{"\x80","\xf0\x80\x80\x80","\xed\xa0\x80","\xff"}) {
            auto result=lang::utf8::scan(prefix+tail+"0123456789");
            check(result.error==length && result.scalars==length && !result.missing,"invalid UTF-8 after ASCII run");
        }
        auto partial=lang::utf8::scan(prefix+"\xf0\x9f");
        check(partial.error==length && partial.scalars==length && partial.missing==2,"truncated UTF-8 after ASCII run");
        auto text=prefix+"é😀"+prefix;
        auto scan=lang::utf8::scan(text);
        check(!scan.error && scan.scalars==2*length+2,"mixed UTF-8 scalar count");
        for (bool binary:{false,true}) {
            auto units=binary?text.size():scan.scalars;
            auto [p,unicode]=lang::sequence::blob_plan(text,units,3,length,units-length,1);
            unsigned visits=0;
            lang::sequence::walk(text,unicode,p,[&](auto piece){
                ++visits;
                check(piece=="é😀","contiguous slice preserves encoded bytes");
            });
            check(visits==1,"one contiguous visit");
        }
    }
    auto ctx=context(1024,1024);
    for (auto [data,valid,count]:std::vector<std::tuple<std::string,bool,unsigned>>{
        {"",true,0},{std::string("a\0b",3),true,3},{"é😀",true,2},{"\x7f",true,1},
        {"\xc2\x80",true,1},{"\xdf\xbf",true,1},{"\xe0\xa0\x80",true,1},{"\xef\xbf\xbf",true,1},{"\xf4\x8f\xbf\xbf",true,1},
        {"\x80",false,0},{"\xc0\xaf",false,0},{"\xc1\xbf",false,0},{"\xe0\x9f\xbf",false,0},{"\xed\xa0\x80",false,0},
        {"\xf0\x8f\xbf\xbf",false,0},{"\xf4\x90\x80\x80",false,0},{"\xf5\x80\x80\x80",false,0},{"\xe2\x82",false,0},
        {"\xe2\x28\xa1",false,0},{"\xfe",false,0},{"\xff",false,0}}) {
        auto* value=make(ctx.get(),data);
        check(value && (new_lang_blob_is_utf8(value)!=0)==valid,"UTF-8 boundary oracle");
        check(new_lang_blob_byte_length(value)==data.size(),"exact byte length");
        uint64_t occurrences[256]{};
        for (unsigned char byte:data) ++occurrences[byte];
        for (unsigned byte=0;byte<256;++byte)
            check(new_lang_blob_count_byte(value,byte)==occurrences[byte],"byte histogram oracle");
        if (valid) check(new_lang_blob_scalar_length(value)==count,"Unicode scalar count");
        auto* text=make(ctx.get(),data,true);
        check((text!=nullptr)==valid,"validation at Text boundary");
        if (text) check(new_lang_blob_transfer(ctx.get(),nullptr,0,&text,1)==NEW_LANG_OK,"release Text");
        check(new_lang_blob_transfer(ctx.get(),nullptr,0,&value,1)==NEW_LANG_OK && !new_lang_blob_live(ctx.get()),"release Bytes");
    }
}
void find_bytes() {
    // All binary words up to length ten, with every possible pattern up to
    // length six. Include zero bytes, overlapping matches and signed chars.
    auto word=[](unsigned code) {
        std::string bytes;
        for (;code>1;code>>=1) bytes.push_back(code&1?char(0xff):char(0));
        return bytes;
    };
    auto ctx=context(1024,4096);
    for (unsigned j=1;j<128;++j) {
        auto pattern=word(j);
        auto* needle=make(ctx.get(),pattern);
        check(needle!=nullptr,"substring pattern");
        for (unsigned i=1;i<2048;++i) {
            auto source=word(i);
            auto* data=make(ctx.get(),source);
            check(data!=nullptr,"substring input");
            for (std::size_t start=0;start<=source.size()+1;++start) {
                auto expected=source.find(pattern,start);
                auto actual=new_lang_blob_find(data,needle,start);
                check(actual==(expected==std::string::npos?UINT64_MAX:expected),"substring offset oracle");
            }
            check(new_lang_blob_find(data,needle,UINT64_MAX)==UINT64_MAX,"substring large start");
            check(new_lang_blob_transfer(ctx.get(),nullptr,0,&data,1)==NEW_LANG_OK,"release substring input");
        }
        check(new_lang_blob_transfer(ctx.get(),nullptr,0,&needle,1)==NEW_LANG_OK,"release pattern");
    }
}
void json_strings() {
    auto ctx=context(1024,4096);
    auto* c=ctx.get();
    auto release=[&](new_lang_blob* v) {
        check(new_lang_blob_transfer(c,nullptr,0,&v,1)==NEW_LANG_OK,"release JSON value");
    };
    auto bytes=[](new_lang_blob* v) {
        return std::string_view(reinterpret_cast<const char*>(new_lang_blob_data(v)),new_lang_blob_byte_length(v));
    };
    uint64_t next=99;
    for (std::string value:{"","x","\"","\"\\","\"\\uD800\"","\"\\uDC00\"","\"\\ud800\\ud800\"",
                            "\"\\udbff\\u0000\"","\"\\u000g\"","\"\\x00\"","\"\n\"","\"\x80\"","\"\xed\xa0\x80\""}) {
        auto* raw=make(c,value);
        check(raw!=nullptr,"JSON invalid input allocation");
        auto live=new_lang_blob_live(c);
        for (auto start:{uint64_t(0),UINT64_MAX}) {
            next=99;
            check(!new_lang_blob_json_read(c,raw,start,&next) && !next && new_lang_blob_status(c)==NEW_LANG_OK,
                  "invalid JSON token has no payload");
            check(live==new_lang_blob_live(c),"invalid JSON token consumes no memory");
        }
        release(raw);
    }
    const std::string input="xx\"a\\u0000\\n\\t\\b\\f\\r\\\"\\/\\\\\\uDBfF\\uDfFf\"tail";
    auto* raw=make(c,input);
    auto* token=new_lang_blob_json_read(c,raw,2,&next);
    check(token && next==input.size()-4,"JSON token offset");
    check(bytes(token)==std::string("a\0",2)+"\n\t\b\f\r\"/\\\xf4\x8f\xbf\xbf","JSON scalar decoding");
    release(raw);
    auto* quoted=new_lang_blob_json_quote(c,token);
    check(quoted && bytes(quoted)=="\"a\\u0000\\u000a\\u0009\\u0008\\u000c\\u000d\\\"/\\\\\xf4\x8f\xbf\xbf\"",
          "JSON canonical escape spelling");
    release(token);
    auto* back=new_lang_blob_json_read(c,quoted,0,&next);
    check(back && next==bytes(quoted).size(),"JSON round trip");
    release(quoted);
    release(back);
    check(!new_lang_blob_live(c),"no JSON handles left");
    auto small=context(7,32);
    auto* control=make(small.get(),"\n",true);
    check(!new_lang_blob_json_quote(small.get(),control) && new_lang_blob_status(small.get())==NEW_LANG_BLOB_BYTES,
          "quote checks expansion before allocation");
    auto tight=context(8,8);
    auto* escaped=make(tight.get(),"\"\\u0000\"");
    check(!new_lang_blob_json_read(tight.get(),escaped,0,&next) && !next &&
          new_lang_blob_status(tight.get())==NEW_LANG_BLOB_MEMORY,"JSON live budget failure");
    check(!new_lang_blob_json_read(tight.get(),escaped,1,&next) && new_lang_blob_status(tight.get())==NEW_LANG_OK,
          "invalid token clears previous error");
    auto exact=context(8,9);
    auto* text=make(exact.get(),"\t",true);
    check(new_lang_blob_json_quote(exact.get(),text) && new_lang_blob_live(exact.get())==9,"quote exact budget");
}
void find_any() {
    auto ctx=context(1024,4096);
    std::string source;
    for (unsigned i=0;i<256;++i) source.push_back(static_cast<char>(i));
    source+=source;
    auto* blob=make(ctx.get(),source);
    check(blob!=nullptr,"byte search input");
    for (unsigned i=0;i<256;++i) {
        auto subset=source.substr(i,i%19);
        auto* needles=make(ctx.get(),subset);
        check(needles!=nullptr,"byte search delimiter set");
        for (std::size_t start=0;start<=source.size()+1;++start) {
            auto expected=source.find_first_of(subset,start);
            auto stop=source.find_first_not_of(subset,start);
            auto end=new_lang_blob_skip_any(blob,needles,start);
            check(end==(stop==std::string::npos?source.size():stop),"byte skip offset oracle");
            auto actual=new_lang_blob_find_any(blob,needles,start);
            check(actual==(expected==std::string::npos?UINT64_MAX:expected),"byte search offset oracle");
        }
        check(new_lang_blob_skip_any(blob,needles,UINT64_MAX)==source.size(),"byte skip large start");
        check(new_lang_blob_find_any(blob,needles,UINT64_MAX)==UINT64_MAX,"byte search large start");
        check(new_lang_blob_transfer(ctx.get(),nullptr,0,&needles,1)==NEW_LANG_OK,"release needles");
    }
    check(new_lang_blob_skip_any(blob,blob,0)==source.size(),"skip all 256 byte values");
    check(new_lang_blob_find_any(blob,blob,511)==511,"identical receiver and needles");
    check(new_lang_blob_transfer(ctx.get(),nullptr,0,&blob,1)==NEW_LANG_OK,"release input");
}
void adopt() {
    auto ctx=context(8192,8192);
    std::string large(8193,'x');
    check(!lang::detail::adopt_blob(ctx.get(),std::move(large)) && large.size()==8193 &&
          new_lang_blob_status(ctx.get())==NEW_LANG_BLOB_BYTES,"preflight before adoption");
    large.resize(8192);
    large[1]='\0';
    auto* blob=lang::detail::adopt_blob(ctx.get(),std::move(large));
    check(blob && new_lang_blob_live(ctx.get())==8192 && new_lang_blob_peak(ctx.get())==8192,
          "adoption charges one payload");
    large.assign(8192,'y');
    check(new_lang_blob_data(blob)[1]==0 && new_lang_blob_data(blob)[8191]=='x',"independent adopted data");
    check(!lang::detail::adopt_blob(ctx.get(),"") && new_lang_blob_status(ctx.get())==NEW_LANG_BLOB_MEMORY,
          "empty adoption respects live limit");
    check(new_lang_blob_transfer(ctx.get(),nullptr,0,&blob,1)==NEW_LANG_OK && !new_lang_blob_live(ctx.get()),
          "adopted payload released once");
}
void ownership() {
    auto ctx=context(4,8);
    auto* a=make(ctx.get(),"ab"),*b=make(ctx.get(),"cd");
    check(a && b && new_lang_blob_live(ctx.get())==4,"initial references");
    auto* c=new_lang_blob_concat(ctx.get(),a,b);
    check(c && new_lang_blob_peak(ctx.get())==8 && new_lang_blob_byte_length(c)==4,"concat bounded");
    check(!new_lang_blob_concat(ctx.get(),c,a) && new_lang_blob_status(ctx.get())==NEW_LANG_BLOB_BYTES,"preflight value size");
    new_lang_blob* acquire[]={c,c};new_lang_blob* release[]={a,b,c};
    check(new_lang_blob_transfer(ctx.get(),acquire,2,release,3)==NEW_LANG_OK && new_lang_blob_live(ctx.get())==8,"atomic retain before release");
    check(new_lang_blob_transfer(ctx.get(),acquire,2,nullptr,0)==NEW_LANG_BLOB_MEMORY && new_lang_blob_live(ctx.get())==8,"failed transfer unchanged");
    check(new_lang_blob_transfer(ctx.get(),nullptr,0,acquire,2)==NEW_LANG_OK && !new_lang_blob_live(ctx.get()),"aliases released");
    for (unsigned i=0;i<1000;++i) {
        auto* empty=make(ctx.get(),"");
        check(empty && new_lang_blob_live(ctx.get())==1,"empty has nonzero charge");
        check(new_lang_blob_transfer(ctx.get(),nullptr,0,&empty,1)==NEW_LANG_OK && !new_lang_blob_live(ctx.get()),"empty released");
    }
}
void encoding() {
    auto ctx=context(8,32);
    const std::vector<uint8_t> input{3,0,0,0,0,0,0,0,0,255,1};
    uint64_t offset=0;
    auto* value=new_lang_blob_decode(ctx.get(),input.data(),input.size(),&offset,0);
    check(value && offset==input.size(),"binary decode with NUL");
    std::vector<uint8_t> output(input.size(),0xa5),saved=output;
    check(new_lang_blob_encode(value,output.data(),output.size()-1)==NEW_LANG_OUTPUT_SIZE && output==saved,"short output unchanged");
    check(new_lang_blob_encode(value,output.data(),output.size())==NEW_LANG_OK && output==input,"exact wire roundtrip");
    offset=0;
    check(!new_lang_blob_decode(ctx.get(),input.data(),input.size(),&offset,1) && !offset && new_lang_blob_status(ctx.get())==NEW_LANG_BAD_ARGUMENT,"invalid UTF-8 raw Text");
    check(!new_lang_blob_decode(ctx.get(),input.data(),input.size()-1,&offset,0) && !offset,"truncated wire payload");
    auto* high=make(ctx.get(),"\xff"),*low=make(ctx.get(),"\x7f");
    auto* invalid=make(ctx.get(),"abc\xff");
    check(new_lang_blob_utf8_error_offset(invalid)==3 && new_lang_blob_utf8_error_offset(low)==UINT64_MAX,"UTF-8 invalid sequence offset");
    check(new_lang_blob_compare(high,low)>0 && new_lang_blob_compare(value,value)==0,"unsigned lexicographic compare");
}
void sequences() {
    auto ctx=context(128,256);
    const std::vector<std::string> unicode{"a","é","😀",std::string("\0",1),"e","\xcc\x81"};
    const std::vector<std::string> binary{"a","\xff",std::string("\0",1),"b","\x80","c"};
    const std::vector<uint32_t> scalars{97,233,0x1f600,0,101,769}, bytes{97,255,0,98,128,99};
    for (bool text:{false,true}) for (int n=0;n<=6;++n) {
        const auto& pieces=text?unicode:binary;
        const auto& codes=text?scalars:bytes;
        std::string data;
        for (int i=0;i<n;++i) data+=pieces[i];
        auto* input=make(ctx.get(),data,text);
        auto live=new_lang_blob_live(ctx.get());
        for (int i=-1;i<=n;++i)
            check(new_lang_blob_index(input,i,text)==(i>=0&&i<n?codes[i]:UINT32_MAX),"index oracle");
        check(new_lang_blob_index(input,INT64_MAX,text)==UINT32_MAX,"oversized index");
        for (unsigned mask=0;mask<8;++mask)
        for (int a=-1;a<=n+1;++a) for (int b=-1;b<=n+1;++b)
        for (int64_t step:std::vector<int64_t>{-3,-1,0,1,2,INT64_MAX,INT64_MIN}) {
            auto stride=(mask&4)?step:1;
            int start=(mask&1)?a:(stride<0?n-1:0);
            int stop=(mask&2)?b:(stride<0?-1:n);
            int status=NEW_LANG_OK;
            if (!stride) status=NEW_LANG_SLICE_STEP;
            else if (((mask&1)&&(a<0||a>n||(stride<0&&a==n)))||
                     ((mask&2)&&(b<0||b>n))) status=NEW_LANG_SLICE_BOUNDS;
            std::string expected;
            if (status==NEW_LANG_OK) {
                // For the tiny oracle domain clamp a huge step beyond the
                // length. This avoids signed overflow even at INT64_MIN.
                auto delta=stride>n+1?n+1:stride<-(n+1)?-(n+1):stride;
                for (int64_t i=start;stride>0?i<stop:i>stop;i+=delta) expected+=pieces.at(i);
            }
            auto* result=new_lang_blob_slice(ctx.get(),input,mask,a,b,step,text);
            if (status!=NEW_LANG_OK) {
                check(!result && new_lang_blob_status(ctx.get())==status,"slice typed failure");
                check(new_lang_blob_live(ctx.get())==live,"invalid slice does not allocate");
                continue;
            }
            check(result && new_lang_blob_byte_length(result)==expected.size(),"slice oracle size");
            std::vector<uint8_t> wire(8+expected.size());
            check(new_lang_blob_encode(result,wire.data(),wire.size())==NEW_LANG_OK &&
                std::string(wire.begin()+8,wire.end())==expected,"slice oracle data");
            check(new_lang_blob_transfer(ctx.get(),nullptr,0,&result,1)==NEW_LANG_OK &&
                new_lang_blob_live(ctx.get())==live,"slice released");
        }
        check(new_lang_blob_transfer(ctx.get(),nullptr,0,&input,1)==NEW_LANG_OK &&
            !new_lang_blob_live(ctx.get()),"input released");
    }
    for (uint32_t c:{0u,0x7fu,0x80u,0x7ffu,0x800u,0xd7ffu,0xe000u,0x10ffffu}) {
        auto* value=new_lang_blob_from_scalar(ctx.get(),c);
        check(value && new_lang_blob_index(value,0,true)==c && new_lang_blob_scalar_length(value)==1,"scalar roundtrip");
        check(new_lang_blob_transfer(ctx.get(),nullptr,0,&value,1)==NEW_LANG_OK,"scalar released");
    }
    for (uint32_t c:{0xd800u,0xdfffu,0x110000u,UINT32_MAX})
        check(!new_lang_blob_from_scalar(ctx.get(),c) && new_lang_blob_status(ctx.get())==NEW_LANG_INTERNAL,"invalid scalar rejected");
    auto* malformed=make(ctx.get(),"\xff");
    check(!new_lang_blob_slice(ctx.get(),malformed,0,0,0,0,1) &&
        new_lang_blob_status(ctx.get())==NEW_LANG_BAD_ARGUMENT,"invalid binary input rejected for Text slice");
    auto small=context(4,4);
    auto* input=make(small.get(),"😀",true);
    check(!new_lang_blob_slice(small.get(),input,0,0,0,0,1) &&
        new_lang_blob_status(small.get())==NEW_LANG_BLOB_MEMORY,"slice preflights live charge");
    auto short_value=context(3,16);
    check(!new_lang_blob_from_scalar(short_value.get(),0x1f600) &&
        new_lang_blob_status(short_value.get())==NEW_LANG_BLOB_BYTES,"scalar preflights encoded size");
}

void fields() {
    // Every Unicode White_Space scalar, plus adjacent non-members and NUL.
    constexpr uint32_t spaces[]={9,10,11,12,13,32,133,160,5760,8192,8193,8194,8195,
        8196,8197,8198,8199,8200,8201,8202,8232,8233,8239,8287,12288};
    for (auto c:spaces) {
        std::string space;
        lang::utf8::append_scalar(space,c);
        std::string first="猫";
        first+='\0';
        for (auto other:{8,14,31,132,161,5759,8191,8203,8231,8234,8240,8288,12289,65279})
            lang::utf8::append_scalar(first,other);
        auto ctx=context(1024,1024);
        const auto data=space+first+space+space+"🌳"+space;
        auto* v=make(ctx.get(),data,true);
        const auto begin=space.size(),end=begin+first.size(),last=data.size()-begin;
        uint64_t stop=0;
        check(new_lang_blob_text_bounds_wide(v,0,1,&stop)==begin && stop==last,"wide trim bounds");
        auto packed=[](uint64_t a,uint64_t b){return (a<<32)|b;};
        check(new_lang_blob_text_bounds(v,0,1)==packed(begin,last),"trim bounds");
        check(new_lang_blob_text_bounds(v,0,0)==packed(begin,end),"first field");
        check(new_lang_blob_text_bounds(v,end,0)==packed(last-4,last),"next field");
        for (auto offset:{uint64_t(begin+1),uint64_t(last),uint64_t(data.size()),UINT64_MAX})
            check(new_lang_blob_text_bounds(v,offset,0)==packed(data.size(),data.size()),"invalid boundary or no field");
        check(new_lang_blob_live(ctx.get())==data.size() && new_lang_blob_peak(ctx.get())==data.size(),"zero payload allocation");
    }
}
void cursor() {
    auto ctx=context(1024,1024);
    auto* value=make(ctx.get(),"aé😀",true);
    uint64_t offset=0;
    for (auto [scalar,next]:std::vector<std::pair<uint32_t,uint64_t>>{{'a',1},{0xe9,3},{0x1f600,7}}) {
        uint64_t stop=0;
        check(new_lang_blob_text_next_wide(value,offset,&stop)==scalar && stop==next,"wide UTF-8 cursor");
        auto packed=new_lang_blob_text_next(value,offset);
        check((packed&((1u<<21)-1))==scalar && (packed>>21)==next,"UTF-8 byte cursor next");
        offset=next;
    }
    for (auto invalid:{uint64_t(2),uint64_t(4),uint64_t(6),uint64_t(7),UINT64_MAX})
        check(new_lang_blob_text_next(value,invalid)==UINT64_MAX,"boundary and EOF checked");
    uint64_t unchanged=42;
    check(new_lang_blob_text_next_wide(value,2,&unchanged)==UINT32_MAX && unchanged==42,"wide invalid cursor");
    auto* malformed=make(ctx.get(),"\xf0\x9f",false);
    check(new_lang_blob_text_next(malformed,0)==UINT64_MAX,"truncated raw bytes defensive cursor");
    check(new_lang_blob_text_next(malformed,1)==UINT64_MAX,"continuation defensive cursor");
    check(new_lang_blob_transfer(ctx.get(),nullptr,0,&value,1)==0,"release cursor source");
    check(new_lang_blob_transfer(ctx.get(),nullptr,0,&malformed,1)==0,"release malformed cursor source");
}

}
int main() {
    try {unicode();json_strings();find_bytes();find_any();adopt();ownership();encoding();sequences();fields();cursor();std::cout<<"Text/Bytes runtime: "<<checks<<" checks, 0 failures\n";}
    catch (const std::exception& e) {std::cerr<<"FAILED: "<<e.what()<<'\n';return 1;}
}
