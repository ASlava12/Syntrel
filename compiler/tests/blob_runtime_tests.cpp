#include "../runtime/blob_storage.hpp"
#include "../runtime/blob_cache.hpp"
#include "lang/blob_runtime.h"
#include "lang/utf8.hpp"
#include "lang/sequence.hpp"
#include <algorithm>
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
using Context=std::unique_ptr<syntrel_blob_context,decltype(&syntrel_blob_context_destroy)>;
Context context(uint64_t bytes,uint64_t live) {return {syntrel_blob_context_create(bytes,live),syntrel_blob_context_destroy};}
syntrel_blob* make(syntrel_blob_context* c,std::string_view value,bool text=false) {
    return syntrel_blob_from_bytes(c,reinterpret_cast<const uint8_t*>(value.data()),value.size(),text);
}
void integer_text() {
    const uint8_t minimum[]={0,0,0,0,0,0,0,128};
    auto exact=context(20,20);
    auto* text=syntrel_blob_from_integer(exact.get(),minimum,64,1);
    check(text && syntrel_blob_live(exact.get())==20 &&
          std::string_view(reinterpret_cast<const char*>(syntrel_blob_data(text)),
                           syntrel_blob_byte_length(text))=="-9223372036854775808","minimum signed decimal");
    auto small=context(19,20);
    check(!syntrel_blob_from_integer(small.get(),minimum,64,1) &&
          syntrel_blob_status(small.get())==SYNTREL_BLOB_BYTES && !syntrel_blob_live(small.get()),
          "decimal byte budget");
    uint64_t needed=0,prefix=1,limit=0;
    syntrel_blob_byte_error(small.get(),&needed,&prefix,&limit);
    check(needed==20 && !prefix && limit==19,"decimal byte denial details");
    auto limited=context(20,19);
    check(!syntrel_blob_from_integer(limited.get(),minimum,64,1) &&
          syntrel_blob_status(limited.get())==SYNTREL_BLOB_MEMORY && !syntrel_blob_live(limited.get()),
          "decimal live budget");
    uint64_t charged=0;
    check(syntrel_blob_live_error(limited.get(),&needed,&charged,&limit) &&
          needed==20 && !charged && limit==19,"decimal live denial details");
    auto reused=context(20,3);
    auto* a=syntrel_blob_from_bytes(reused.get(),minimum,2,0);
    check(a && syntrel_blob_retain_pair(reused.get(),a,a)==SYNTREL_BLOB_MEMORY &&
          syntrel_blob_live_error(reused.get(),&needed,&charged,&limit) &&
          needed==2 && charged==2 && limit==3 && syntrel_blob_live(reused.get())==2,
          "first denied reference leaves the account intact");
    check(!syntrel_blob_release_one(reused.get(),a) &&
          !syntrel_blob_live_error(reused.get(),&needed,&charged,&limit),"no stale live denial after release");
}
void unicode() {
    // Every legal scalar and every proper nonempty prefix of its encoding.
    std::string encoded;
    for (uint32_t c=0;c<=0x10ffff;++c) {
        if (!lang::utf8::scalar(c)) continue;
        encoded.clear();
        lang::utf8::append_scalar(encoded,c);
        auto full=lang::utf8::scan(encoded);
        check(!full.error && full.scalars==1 && !full.missing,"UTF-8 scalar accepted");
        for (size_t n=1;n<encoded.size();++n) {
            auto prefix=lang::utf8::scan(std::string_view(encoded).substr(0,n));
            check(prefix.error==0 && !prefix.scalars && prefix.missing==encoded.size()-n,
                  "UTF-8 scalar prefix reports exact pending bytes");
        }
    }
    // Exact allocations expose any overread of the last word under ASan.
    for (size_t size=1;size<=96;++size) {
        auto data=std::make_unique<char[]>(size);
        std::fill_n(data.get(),size,'a');
        for (size_t start=0;start<8 && start<size;++start) {
            std::string_view input(data.get()+start,size-start);
            auto plain=lang::utf8::scan(input);
            check(!plain.error && plain.scalars==input.size(),"unaligned ASCII run");
            for (size_t pos=start;pos<size;++pos) {
                data[pos]=static_cast<char>(0xff);
                auto bad=lang::utf8::scan(input);
                check(bad.error==pos-start && bad.scalars==pos-start && !bad.missing,
                      "invalid UTF-8 at every word and block offset");
                data[pos]='a';
            }
        }
    }
    for (auto bytes:{"\xe0\x9f","\xed\xa0","\xf0\x8f","\xf4\x90","\xf1\x80x","\xf1\x80\x80x"}) {
        auto invalid=lang::utf8::scan(bytes);
        check(invalid.error==0 && !invalid.missing,"invalid prefix cannot be completed");
    }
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
        check(value && (syntrel_blob_is_utf8(value)!=0)==valid,"UTF-8 boundary oracle");
        check(syntrel_blob_byte_length(value)==data.size(),"exact byte length");
        uint64_t occurrences[256]{};
        for (unsigned char byte:data) ++occurrences[byte];
        for (unsigned byte=0;byte<256;++byte)
            check(syntrel_blob_count_byte(value,byte)==occurrences[byte],"byte histogram oracle");
        if (valid) check(syntrel_blob_scalar_length(value)==count,"Unicode scalar count");
        auto* text=make(ctx.get(),data,true);
        check((text!=nullptr)==valid,"validation at Text boundary");
        if (text) check(syntrel_blob_transfer(ctx.get(),nullptr,0,&text,1)==SYNTREL_OK,"release Text");
        check(syntrel_blob_transfer(ctx.get(),nullptr,0,&value,1)==SYNTREL_OK && !syntrel_blob_live(ctx.get()),"release Bytes");
    }
}
void ascii_comparison() {
    using lang::sequence::eq_ignore_ascii_case;
    auto fold=[](int n) {return n>=65 && n<=90?n+32:n;};
    for (size_t n:{1,2,3,4,7,8,15,16,32}) {
        // Exact allocations let ASan detect reads past short inputs even
        // when a std::string would have spare capacity.
        auto left=std::make_unique<char[]>(n);
        auto right=std::make_unique<char[]>(n);
        std::fill_n(left.get(),n,'A');
        std::fill_n(right.get(),n,'a');
        std::string_view x(left.get(),n),y(right.get(),n);
        check(!eq_ignore_ascii_case(x,y.substr(1)),"unequal ASCII lengths");
        for (int a=0;a<256;++a) for (int b=0;b<256;++b) {
            auto i=(a+3*b)%n;
            left[i]=static_cast<char>(a);
            right[i]=static_cast<char>(b);
            check(eq_ignore_ascii_case(x,y)==(fold(a)==fold(b)),"all ASCII fold pairs");
            left[i]='A';right[i]='a';
        }
    }
    for (size_t n=0;n<=81;++n) {
        std::string pattern(n,'Z');
        for (size_t pad=0;pad<16;++pad) {
            std::string input(pad,'!');
            input.append(n,'z');
            check(eq_ignore_ascii_case(input,pattern,pad,input.size()),"unaligned ASCII match");
            check(!eq_ignore_ascii_case(input,pattern,pad,input.size()+1),"range beyond view");
            for (size_t i=pad;i<input.size();++i) {
                input[i]='[';
                check(!eq_ignore_ascii_case(input,pattern,pad,input.size()),"mismatch in any lane or tail");
                input[i]='z';
            }
        }
    }
}
void byte_range() {
    auto ctx=context(512,512);
    std::string source;
    for (unsigned i=0;i<256;++i) source.push_back(static_cast<char>(i));
    source+=source;
    auto* blob=make(ctx.get(),source);
    check(blob!=nullptr,"byte range fixture");
    for (unsigned i=0;i<256;++i) {
        for (int reverse:{0,1}) {
            auto search=[&](uint64_t begin,uint64_t end) {
                return syntrel_blob_find_byte_range(blob,i,begin,end,reverse);
            };
            check(search(0,512)==i+(reverse?256:0),"first and last byte offsets");
            check(search(i+1,i+256)==UINT64_MAX,"both outside byte range");
            check(search(i,i+1)==i && search(i+1,i+257)==i+256,"included byte boundary");
            check(search(i,i)==UINT64_MAX && search(i+1,i)==UINT64_MAX &&
                  search(0,UINT64_MAX)==UINT64_MAX,"invalid or empty byte range");
        }
    }
    check(syntrel_blob_find_byte_range(blob,256,0,512,0)==UINT64_MAX,"invalid byte");
    check(syntrel_blob_release_one(ctx.get(),blob)==SYNTREL_OK,"release byte range fixture");
}
void find_bytes() {
    // Use exact allocations so sanitizers see even a one-byte overread.
    for (const auto& pattern : {std::string("\x00",1),std::string("\xff",1),std::string("\x00\xff",2),std::string("\xff\0\xff\0",4),
                                std::string("aa"),std::string("abab"),std::string("\r\n\r\n")}) {
        for (size_t size=0;size<=70;++size) {
            auto storage=std::make_unique<char[]>(size);
            for (size_t pos=0;pos<=size;++pos) {
                std::fill_n(storage.get(),size,pattern.size()==1?char(42):pattern.front());
                // Include truncated words at the end and multiple full matches.
                for (auto at=pos;at<size;at+=pattern.size()+17)
                    std::copy_n(pattern.data(),std::min(pattern.size(),size-at),storage.get()+at);
                std::string_view input(storage.get(),size);
                for (size_t bound=0;bound<=size;++bound) {
                    const auto first=input.find(pattern,bound);
                    const auto last=input.substr(0,bound).rfind(pattern);
                    check(lang::sequence::find_bytes(input,pattern,bound).value_or(UINT64_MAX)==
                          (first==input.npos?UINT64_MAX:first),"forward block search");
                    check(lang::sequence::rfind_bytes(input,pattern,bound).value_or(UINT64_MAX)==
                          (last==input.npos?UINT64_MAX:last),"reverse block search");
                }
            }
        }
    }
    // Dense false candidates, sparse tails and every alignment of a short word.
    for (std::string pattern : {"ab","abcd"}) {
        const auto width=pattern.size();
        for (std::size_t pad=0;pad<8;++pad) {
            std::string source(16384+pad,'a');
            const auto offset=source.size();
            source+=pattern;
            source.append(4096,'x');
            source+=pattern.substr(0,width-1);
            check(lang::sequence::find_bytes(source,pattern,pad)==offset,"dense word hit");
            check(!lang::sequence::find_bytes(source,pattern,offset+1),"incomplete final word");
            check(lang::sequence::rfind_bytes(source,pattern,source.size())==offset,"reverse sparse word hit");
            check(!lang::sequence::rfind_bytes(source,pattern,offset+width-1),"reverse stop inside word");
        }
    }
    // A long shared suffix makes a naive reverse comparison quadratic.
    std::string periodic(1000000,'a');
    std::string near_match(4096,'a');
    near_match.front()='b';
    check(!lang::sequence::rfind_bytes(periodic,near_match,periodic.size()),"long reverse miss");
    periodic[7]='b';
    check(lang::sequence::rfind_bytes(periodic,near_match,periodic.size())==7,"long reverse hit");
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
                auto actual=syntrel_blob_find(data,needle,start);
                check(actual==(expected==std::string::npos?UINT64_MAX:expected),"substring offset oracle");
                const auto stop=start;
                auto last=stop>source.size()?std::string_view::npos:std::string_view(source).substr(0,stop).rfind(pattern);
                check(syntrel_blob_rfind(data,needle,stop)==(last==std::string_view::npos?UINT64_MAX:last),
                      "reverse substring prefix oracle");
            }
            check(syntrel_blob_find(data,needle,UINT64_MAX)==UINT64_MAX,"substring large start");
            check(syntrel_blob_rfind(data,needle,UINT64_MAX)==UINT64_MAX,"substring large stop");
            check(syntrel_blob_transfer(ctx.get(),nullptr,0,&data,1)==SYNTREL_OK,"release substring input");
        }
        check(syntrel_blob_transfer(ctx.get(),nullptr,0,&needle,1)==SYNTREL_OK,"release pattern");
    }
}
void json_strings() {
    auto ctx=context(1024,4096);
    auto* c=ctx.get();
    auto release=[&](syntrel_blob* v) {
        check(syntrel_blob_transfer(c,nullptr,0,&v,1)==SYNTREL_OK,"release JSON value");
    };
    auto bytes=[](syntrel_blob* v) {
        return std::string_view(reinterpret_cast<const char*>(syntrel_blob_data(v)),syntrel_blob_byte_length(v));
    };
    uint64_t next=99;
    for (std::string value:{"","x","\"","\"\\","\"\\uD800\"","\"\\uDC00\"","\"\\ud800\\ud800\"",
                            "\"\\udbff\\u0000\"","\"\\u000g\"","\"\\x00\"","\"\n\"","\"\x80\"","\"\xed\xa0\x80\""}) {
        auto* raw=make(c,value);
        check(raw!=nullptr,"JSON invalid input allocation");
        auto live=syntrel_blob_live(c);
        for (auto start:{uint64_t(0),UINT64_MAX}) {
            next=99;
            check(!syntrel_blob_json_read(c,raw,start,&next) && !next && syntrel_blob_status(c)==SYNTREL_OK,
                  "invalid JSON token has no payload");
            check(live==syntrel_blob_live(c),"invalid JSON token consumes no memory");
        }
        release(raw);
    }
    const std::string input="xx\"a\\u0000\\n\\t\\b\\f\\r\\\"\\/\\\\\\uDBfF\\uDfFf\"tail";
    auto* raw=make(c,input);
    auto* token=syntrel_blob_json_read(c,raw,2,&next);
    check(token && next==input.size()-4,"JSON token offset");
    check(bytes(token)==std::string("a\0",2)+"\n\t\b\f\r\"/\\\xf4\x8f\xbf\xbf","JSON scalar decoding");
    release(raw);
    auto* quoted=syntrel_blob_json_quote(c,token);
    check(quoted && bytes(quoted)=="\"a\\u0000\\u000a\\u0009\\u0008\\u000c\\u000d\\\"/\\\\\xf4\x8f\xbf\xbf\"",
          "JSON canonical escape spelling");
    release(token);
    auto* back=syntrel_blob_json_read(c,quoted,0,&next);
    check(back && next==bytes(quoted).size(),"JSON round trip");
    release(quoted);
    release(back);
    check(!syntrel_blob_live(c),"no JSON handles left");
    auto small=context(7,32);
    auto* control=make(small.get(),"\n",true);
    check(!syntrel_blob_json_quote(small.get(),control) && syntrel_blob_status(small.get())==SYNTREL_BLOB_BYTES,
          "quote checks expansion before allocation");
    auto tight=context(8,8);
    auto* escaped=make(tight.get(),"\"\\u0000\"");
    check(!syntrel_blob_json_read(tight.get(),escaped,0,&next) && !next &&
          syntrel_blob_status(tight.get())==SYNTREL_BLOB_MEMORY,"JSON live budget failure");
    check(!syntrel_blob_json_read(tight.get(),escaped,1,&next) && syntrel_blob_status(tight.get())==SYNTREL_OK,
          "invalid token clears previous error");
    auto exact=context(8,9);
    auto* text=make(exact.get(),"\t",true);
    check(syntrel_blob_json_quote(exact.get(),text) && syntrel_blob_live(exact.get())==9,"quote exact budget");
}
void storage_boundary() {
    constexpr auto limit=syntrel_blob::share_min;
    auto ctx=context(limit+1,3*limit);
    auto* c=ctx.get();
    for (auto size:{size_t(0),limit-1,limit,limit+1}) {
        auto* v=make(c,std::string(size,'a'));
        check(v && v->view().size()==size && bool(v->shared())==(size>=limit),
              "published size selects storage at the exact boundary");
        check(syntrel_blob_capacity(v)>=size && syntrel_blob_shares_storage(v,v),
              "profile capacity and identity across storage boundary");
        check(!syntrel_blob_release_one(c,v) && !syntrel_blob_live(c),"release both storage kinds");
    }
    syntrel_blob node;
    node.buffer().reserve(limit);
    node.buffer().assign("short");
    node.publish();
    check(!node.shared() && node.view()=="short","capacity does not select shared storage");
    node.recycle();
    check(node.view().empty() && node.buffer().empty(),"recycling clears the published view");
    node.buffer().assign(limit,'b');
    node.publish();
    check(node.shared() && node.view()==**node.shared(),"private buffer becomes a shared range");
    // Simulate unwinding after the builder filled the buffer but before publication.
    syntrel_blob unfinished;
    unfinished.buffer().assign(limit,'c');
    check(!unfinished.shared(),"unpublished buffer stays private");
}
void large_ranges() {
    constexpr size_t n=2*syntrel_blob::share_min;
    std::string body(n,'x');
    body.replace(n-2,2,"é");
    auto raw="[\""+body+"\"]";
    uint64_t next=99;
    auto ctx=context(raw.size(),4*n);
    auto* c=ctx.get();
    auto* source=make(c,raw);
    auto* token=syntrel_blob_json_read(c,source,1,&next);
    check(token && next==n+3 && token->view()==body && token->view().data()==source->view().data()+2,
          "dominant plain JSON string shares validated bytes");
    std::weak_ptr<const std::string> backing=*token->shared();
    check(syntrel_blob_live(c)==raw.size()+n && !syntrel_blob_release_one(c,source) &&
          syntrel_blob_live(c)==n && token->view()==body,"independent charge and lifetime");
    auto* first=syntrel_blob_slice(c,token,1,n/16,0,0,1);
    check(first && first->view().data()==token->view().data()+n/16 && first->view().ends_with("é"),
          "contiguous Text slice shares UTF-8 storage");
    auto* second=syntrel_blob_slice(c,first,1,n/16,0,0,0);
    check(second && second->view().data()!=first->view().data()+n/16 &&
          second->view()==std::string_view(body).substr(n/8),"nested slices bound retention against original capacity");
    auto* small=syntrel_blob_slice(c,first,3,0,8,0,0);
    check(small && small->view()=="xxxxxxxx" && !small->shared(),"short field has private storage");
    check(syntrel_blob_shares_storage(token,first) &&
          syntrel_blob_capacity(first)==syntrel_blob_capacity(token) &&
          !syntrel_blob_shares_storage(first,second) && !syntrel_blob_shares_storage(first,small),
          "profile distinguishes a shared range from a fresh large owner and a short copy");
    check(!syntrel_blob_release_one(c,token) && !backing.expired() && first->view().ends_with("é"),
          "last view keeps original bytes alive");
    check(!syntrel_blob_release_one(c,first) && backing.expired(),
          "destroy shared storage when the last view is released");
    for (auto* part:{second,small}) check(!syntrel_blob_release_one(c,part),"release copy");
    check(!syntrel_blob_live(c),"all range charges returned");
    auto tight=context(raw.size(),raw.size()+n-1);
    source=make(tight.get(),raw);
    check(!syntrel_blob_json_read(tight.get(),source,1,&next) && !next &&
          syntrel_blob_status(tight.get())==SYNTREL_BLOB_MEMORY,"sharing still obeys live budget");
    auto escaped=context(n+8,3*n);
    auto* input=make(escaped.get(),"\""+body+"\\n\"");
    auto* decoded=syntrel_blob_json_read(escaped.get(),input,0,&next);
    check(decoded && next==n+4 && decoded->view()==body+"\n","large escaped string is decoded");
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
            auto end=syntrel_blob_skip_any(blob,needles,start);
            check(end==(stop==std::string::npos?source.size():stop),"byte skip offset oracle");
            auto actual=syntrel_blob_find_any(blob,needles,start);
            check(actual==(expected==std::string::npos?UINT64_MAX:expected),"byte search offset oracle");
        }
        check(syntrel_blob_skip_any(blob,needles,UINT64_MAX)==source.size(),"byte skip large start");
        check(syntrel_blob_find_any(blob,needles,UINT64_MAX)==UINT64_MAX,"byte search large start");
        check(syntrel_blob_transfer(ctx.get(),nullptr,0,&needles,1)==SYNTREL_OK,"release needles");
    }
    check(syntrel_blob_skip_any(blob,blob,0)==source.size(),"skip all 256 byte values");
    check(syntrel_blob_find_any(blob,blob,511)==511,"identical receiver and needles");
    check(syntrel_blob_transfer(ctx.get(),nullptr,0,&blob,1)==SYNTREL_OK,"release input");
}
void scalar_cache() {
    // Seed counts directly to exercise carries without billions of retains.
    syntrel_blob node;
    for (unsigned length:{0u,1u,2u,3u,128u}) {
        node.buffer().assign(length,'x');
        node.publish();
        node.reset(length);
        node.low=UINT32_MAX;
        node.retain();
        check(!node.low && node.high==1,"carry replaces any cached length");
        node.remember(length);
        check(node.high==1,"validation cannot overwrite high references");
        node.retain();
        check(!node.release() && !node.low && node.high==1,"low zero is not the final owner");
        check(!node.release() && node.low==UINT32_MAX && node.high==0,"borrow restores low word");
        node.remember(length);
        check((node.high!=0)==(length>=3),"vacant word can cache again");
        if (length<3) {
            node.low=UINT32_MAX;
            node.high=0x7fffffffu;
            node.retain();
            check(!node.low && node.high==0x80000000u && !node.release() &&
                  node.high==0x7fffffffu,"tiny values keep the entire reference range");
        }
    }
    node.reset(UINT64_MAX);
    node.remember(UINT64_C(1)<<31);
    check(node.cached_scalars()==UINT64_MAX,"unrepresentable counts stay uncached");
    node.remember(INT32_MAX);
    check(node.cached_scalars()==INT32_MAX && node.release(),"maximum cache entry");

    // Recycle both inline strings and heap buffers of the same size.
    for (size_t size:{8u,256u}) {
        auto owner=context(size,size);
        auto* c=owner.get();
        std::string bytes(size,'x');
        auto* first=make(c,bytes,true);
        check(first && first->cached_scalars()==size,"validated Text publishes count");
        check(!syntrel_blob_release_one(c,first),"release validated Text");
        bytes.back()=static_cast<char>(0xff);
        auto* invalid=make(c,bytes);
        check(invalid==first && invalid->cached_scalars()==UINT64_MAX,"reuse clears cached count");
        for (int i=0;i<2;++i)
            check(syntrel_blob_utf8_error_offset(invalid)==size-1 &&
                  invalid->cached_scalars()==UINT64_MAX,"invalid suffix never publishes prefix count");
        check(!syntrel_blob_release_one(c,invalid),"release invalid Bytes");
        bytes.replace(size-2,2,"é");
        auto* valid=make(c,bytes);
        check(valid && valid->cached_scalars()==UINT64_MAX && syntrel_blob_is_utf8(valid) &&
              valid->cached_scalars()==size-1 && syntrel_blob_scalar_length(valid)==size-1,
              "successful decode publishes the scalar count on Bytes");
        check(syntrel_blob_live(c)==size && syntrel_blob_peak(c)==size &&
              !syntrel_blob_release_one(c,valid),"metadata leaves logical charge unchanged");
        auto* empty=make(c,"",true);
        check(empty && empty->cached_scalars()==0 && syntrel_blob_scalar_length(empty)==0 &&
              !syntrel_blob_release_one(c,empty),"zero scalars is a known count");
    }
}
void adopt() {
    auto ctx=context(8192,8192);
    std::string large(8193,'x');
    check(!lang::detail::adopt_blob(ctx.get(),std::move(large)) && large.size()==8193 &&
          syntrel_blob_status(ctx.get())==SYNTREL_BLOB_BYTES,"preflight before adoption");
    large.resize(8192);
    large[1]='\0';
    auto* blob=lang::detail::adopt_blob(ctx.get(),std::move(large));
    check(blob && syntrel_blob_live(ctx.get())==8192 && syntrel_blob_peak(ctx.get())==8192,
          "adoption charges one payload");
    large.assign(8192,'y');
    check(syntrel_blob_data(blob)[1]==0 && syntrel_blob_data(blob)[8191]=='x',"independent adopted data");
    check(!lang::detail::adopt_blob(ctx.get(),"") && syntrel_blob_status(ctx.get())==SYNTREL_BLOB_MEMORY,
          "empty adoption respects live limit");
    check(syntrel_blob_transfer(ctx.get(),nullptr,0,&blob,1)==SYNTREL_OK && !syntrel_blob_live(ctx.get()),
          "adopted payload released once");
}
void record_transfers() {
    // All four incoming slots and the surrendered owner can alias, be
    // absent, or refer to either a nonempty or a zero-byte value.
    for (unsigned pattern=0;pattern<243;++pattern) for (unsigned limit=4;limit<=16;++limit) {
        auto run=[&](bool direct) {
            auto owner=context(3,limit);
            auto* c=owner.get();
            syntrel_blob* values[]={nullptr,make(c,"abc",true),make(c,"")};
            syntrel_blob* batch[4];
            unsigned code=pattern;
            for (auto& slot:batch) {
                slot=values[code%3];
                code/=3;
            }
            auto* outgoing=values[code];
            auto status=direct?syntrel_blob_acquire_four(c,batch[0],batch[1],batch[2],batch[3],outgoing):
                               syntrel_blob_transfer(c,batch,4,&outgoing,1);
            auto result=std::tuple{status,syntrel_blob_status(c),syntrel_blob_live(c),syntrel_blob_peak(c)};
            if (status==SYNTREL_OK) {
                values[code]=nullptr;
                auto dropped=direct?syntrel_blob_release_four(c,batch[0],batch[1],batch[2],batch[3]):
                                    syntrel_blob_transfer(c,nullptr,0,batch,4);
                check(dropped==SYNTREL_OK,"release all record fields");
            }
            check(!syntrel_blob_release_pair(c,values[1],values[2]) && !syntrel_blob_live(c),
                  "release remaining owners after commit or rollback");
            return result;
        };
        check(run(true)==run(false),"direct record ABI matches array transfer");
    }
}
void direct_transfers() {
    // All pairs, including two references to the same allocation. Budgets cover
    // cases in which only the first retain would fit, so a failed pair must roll back.
    for (unsigned count:{1,2}) for (unsigned i=0;i<3;++i) for (unsigned j=0;j<(count==1?1u:3u);++j)
        for (unsigned limit=4;limit<=10;++limit) {
            auto run=[&](bool direct) {
                auto ctx=context(3,limit);
                auto* c=ctx.get();
                syntrel_blob* values[]={nullptr,make(c,"abc",true),make(c,"")};
                syntrel_blob* batch[]={values[i],values[j],nullptr};
                auto status=direct?(count==1?syntrel_blob_retain_one(c,batch[0]):
                    syntrel_blob_retain_pair(c,batch[0],batch[1])):syntrel_blob_transfer(c,batch,3,nullptr,0);
                auto result=std::tuple{status,syntrel_blob_status(c),syntrel_blob_live(c),syntrel_blob_peak(c)};
                if (status==SYNTREL_OK) {
                    auto dropped=direct?(count==1?syntrel_blob_release_one(c,batch[0]):
                        syntrel_blob_release_pair(c,batch[0],batch[1])):syntrel_blob_transfer(c,nullptr,0,batch,3);
                    check(dropped==SYNTREL_OK,"drop acquired occurrences");
                }
                check(syntrel_blob_live(c)==4 && syntrel_blob_peak(c)==std::get<3>(result),
                      "direct transfer preserves prior owners and peak");
                check(syntrel_blob_release_pair(c,values[1],values[2])==SYNTREL_OK &&
                      !syntrel_blob_live(c) && syntrel_blob_status(c)==SYNTREL_OK,"drop original owners");
                return result;
            };
            check(run(true)==run(false),"direct reference ABI matches padded transfer");
        }
    auto ctx=context(3,6);
    auto* c=ctx.get();
    auto* v=make(c,"abc");
    check(!syntrel_blob_retain_one(c,v) && !syntrel_blob_release_pair(c,v,v) && !syntrel_blob_live(c),
          "release the final two references to one allocation together");
}
void single_transfers() {
    // Compare the single-slot paths with the same operations padded with nulls.
    for (uint64_t slots:{1,2}) {
        auto ctx=context(4,6);
        auto* c=ctx.get();
        syntrel_blob* large[]={make(c,"abc",true),nullptr};
        syntrel_blob* small[]={make(c,""),nullptr};
        syntrel_blob* absent[]={nullptr,nullptr};
        check(large[0] && small[0] && syntrel_blob_live(c)==4,"initial Text and empty Bytes");
        check(syntrel_blob_transfer(c,large,slots,nullptr,0)==SYNTREL_BLOB_MEMORY &&
              syntrel_blob_peak(c)==4,"retain over budget does not change peak");
        check(!syntrel_blob_transfer(c,large,slots,large,slots) && syntrel_blob_live(c)==4 &&
              syntrel_blob_status(c)==SYNTREL_OK,"same owner exchange resets failure");
        check(!syntrel_blob_transfer(c,small,slots,nullptr,0) && syntrel_blob_live(c)==5,"retain empty Bytes");
        check(syntrel_blob_transfer(c,large,slots,small,slots)==SYNTREL_BLOB_MEMORY &&
              syntrel_blob_live(c)==5 && syntrel_blob_peak(c)==5,"failed exchange preserves both owners");
        check(!syntrel_blob_transfer(c,nullptr,0,small,slots) && syntrel_blob_live(c)==4,"drop one alias");
        check(!syntrel_blob_transfer(c,large,slots,small,slots) && syntrel_blob_live(c)==6 &&
              syntrel_blob_peak(c)==6,"exchange uses released credit");
        check(!syntrel_blob_transfer(c,absent,slots,nullptr,0) &&
              !syntrel_blob_transfer(c,nullptr,0,absent,slots) && syntrel_blob_live(c)==6,"skip null slots");
        check(!syntrel_blob_transfer(c,absent,slots,large,slots) && syntrel_blob_live(c)==3,"release via exchange");
        check(!syntrel_blob_transfer(c,large,slots,absent,slots) && syntrel_blob_live(c)==6,"retain via exchange");
        check(!syntrel_blob_transfer(c,nullptr,0,large,slots) &&
              !syntrel_blob_transfer(c,nullptr,0,large,slots) && !syntrel_blob_live(c),"release retained aliases");
    }
}
void ownership() {
    {
        auto ctx=context(3,7);
        auto* text=make(ctx.get(),"a:b",true);
        auto* empty=make(ctx.get(),"",true);
        syntrel_blob* rest=nullptr;
        check(!syntrel_blob_strip(ctx.get(),text,empty,0,&rest) && rest==text &&
              syntrel_blob_live(ctx.get())==7,"empty prefix shares storage and charges a reference");
        syntrel_blob* extra=text;
        check(syntrel_blob_strip(ctx.get(),text,empty,1,&extra)==SYNTREL_BLOB_MEMORY && !extra &&
              syntrel_blob_live(ctx.get())==7,"failed retain leaves input and result intact");
        check(!syntrel_blob_strip(ctx.get(),empty,text,1,&extra) && !extra,
              "a miss needs no budget");
        syntrel_blob* refs[]={text,rest,empty};
        check(!syntrel_blob_transfer(ctx.get(),nullptr,0,refs,3) && !syntrel_blob_live(ctx.get()),
              "strip outputs released independently");
    }
    for (unsigned limit:{5u,6u}) {
        auto ctx=context(3,limit);
        auto* text=make(ctx.get(),"a:b",true);
        auto* sep=make(ctx.get(),":",true);
        syntrel_blob *left=text,*right=sep;
        auto code=syntrel_blob_split_once(ctx.get(),text,sep,0,&left,&right);
        if (limit==5) {
            check(code==SYNTREL_BLOB_MEMORY && !left && !right && syntrel_blob_live(ctx.get())==4,
                  "split rolls back the first output if the second exceeds the budget");
        } else {
            check(code==SYNTREL_OK && left && right && syntrel_blob_live(ctx.get())==6,
                  "split fits the exact live budget");
            syntrel_blob* outputs[]={left,right};
            check(!syntrel_blob_transfer(ctx.get(),nullptr,0,outputs,2),"release both split outputs");
        }
        check(syntrel_blob_split_once(ctx.get(),sep,text,1,&left,&right)==SYNTREL_OK &&
              !left && !right && syntrel_blob_live(ctx.get())==4,"miss adds no payload");
        syntrel_blob* inputs[]={text,sep};
        check(!syntrel_blob_transfer(ctx.get(),nullptr,0,inputs,2) && !syntrel_blob_live(ctx.get()),
              "split retains no input");
    }
    {
        auto ascii=context(4,8);
        auto* source=make(ascii.get(),"AéZ",true);
        auto* lower=syntrel_blob_ascii_lower(ascii.get(),source);
        check(lower && syntrel_blob_live(ascii.get())==8 &&
              syntrel_blob_eq_ignore_ascii_case(source,lower),"ASCII case at exact live limit");
        const uint8_t suffix[]={'z'};
        check(syntrel_blob_eq_ascii_range(source,lower,0,4) &&
              syntrel_blob_eq_ascii_range_literal(source,suffix,1,3,4) &&
              !syntrel_blob_eq_ascii_range_literal(source,suffix,1,UINT64_MAX,0) &&
              !syntrel_blob_eq_ascii_range(source,lower,1,5) &&
              syntrel_blob_live(ascii.get())==8,"ASCII range comparison at exact live limit");
        check(!syntrel_blob_ascii_lower(ascii.get(),lower) &&
              syntrel_blob_status(ascii.get())==SYNTREL_BLOB_MEMORY &&
              syntrel_blob_live(ascii.get())==8,"ASCII lower failure keeps both inputs");
        syntrel_blob* refs[]={source,lower};
        check(!syntrel_blob_transfer(ascii.get(),nullptr,0,refs,2) && !syntrel_blob_live(ascii.get()),
              "ASCII lower owners released independently");
    }
    {
        auto ascii=context(17,34);
        for (size_t size=1;size<=17;++size) for (size_t pos=0;pos<size;++pos) {
            for (int byte=0;byte<=255;++byte) {
                std::string bytes(size,'x');
                bytes[pos]=static_cast<char>(byte);
                auto* source=make(ascii.get(),bytes);
                auto* lower=syntrel_blob_ascii_lower(ascii.get(),source);
                check(lower && source->view()==bytes,"ASCII lower preserves input");
                bytes[pos]=lang::sequence::ascii_lower(bytes[pos]);
                check(lower->view()==bytes,"ASCII lower matches scalar conversion at every offset");
                check(!syntrel_blob_release_pair(ascii.get(),source,lower) &&
                      !syntrel_blob_live(ascii.get()),"ASCII lower pair released");
            }
        }
    }
    for (auto bytes:{std::string(""),std::string("aé\0z",5),std::string("éééééééé"),std::string(16,'a')}) {
        auto ascii=context(16,32);
        auto* source=make(ascii.get(),bytes,true);
        auto charge=syntrel_blob_live(ascii.get());
        auto* alias=syntrel_blob_ascii_lower(ascii.get(),source);
        check(alias && alias==source && syntrel_blob_live(ascii.get())==2*charge &&
              syntrel_blob_peak(ascii.get())==2*charge,"unchanged ASCII lower charges each owner");
        check(!syntrel_blob_release_one(ascii.get(),source) && alias->view()==bytes &&
              !syntrel_blob_release_one(ascii.get(),alias) && !syntrel_blob_live(ascii.get()),
              "unchanged ASCII lower survives source release");
    }
    auto ctx=context(4,8);
    auto* a=make(ctx.get(),"ab"),*b=make(ctx.get(),"cd");
    check(a && b && syntrel_blob_live(ctx.get())==4,"initial references");
    auto* c=syntrel_blob_concat(ctx.get(),a,b);
    check(c && syntrel_blob_peak(ctx.get())==8 && syntrel_blob_byte_length(c)==4,"concat bounded");
    check(!syntrel_blob_concat(ctx.get(),c,a) && syntrel_blob_status(ctx.get())==SYNTREL_BLOB_BYTES,"preflight value size");
    syntrel_blob* acquire[]={c,c};syntrel_blob* release[]={a,b,c};
    check(syntrel_blob_transfer(ctx.get(),acquire,2,release,3)==SYNTREL_OK && syntrel_blob_live(ctx.get())==8,"atomic retain before release");
    check(syntrel_blob_transfer(ctx.get(),acquire,2,nullptr,0)==SYNTREL_BLOB_MEMORY && syntrel_blob_live(ctx.get())==8,"failed transfer unchanged");
    check(syntrel_blob_transfer(ctx.get(),nullptr,0,acquire,2)==SYNTREL_OK && !syntrel_blob_live(ctx.get()),"aliases released");
    for (unsigned i=0;i<1000;++i) {
        auto* empty=make(ctx.get(),"");
        check(empty && syntrel_blob_live(ctx.get())==1,"empty has nonzero charge");
        check(syntrel_blob_transfer(ctx.get(),nullptr,0,&empty,1)==SYNTREL_OK && !syntrel_blob_live(ctx.get()),"empty released");
    }
}
void encoding() {
    auto ctx=context(8,32);
    const std::vector<uint8_t> input{3,0,0,0,0,0,0,0,0,255,1};
    uint64_t offset=0;
#if SIZE_MAX == UINT32_MAX
    check(!syntrel_blob_decode(ctx.get(),input.data(),(1ull<<32)+input.size(),&offset,0) &&
          !offset && syntrel_blob_status(ctx.get())==SYNTREL_BAD_ARGUMENT,"oversized 32-bit wire buffer");
#endif
    auto* value=syntrel_blob_decode(ctx.get(),input.data(),input.size(),&offset,0);
    check(value && offset==input.size(),"binary decode with NUL");
    std::vector<uint8_t> output(input.size(),0xa5),saved=output;
    check(syntrel_blob_encode(value,output.data(),output.size()-1)==SYNTREL_OUTPUT_SIZE && output==saved,"short output unchanged");
    check(syntrel_blob_encode(value,output.data(),output.size())==SYNTREL_OK && output==input,"exact wire roundtrip");
    offset=0;
    check(!syntrel_blob_decode(ctx.get(),input.data(),input.size(),&offset,1) && !offset && syntrel_blob_status(ctx.get())==SYNTREL_BAD_ARGUMENT,"invalid UTF-8 raw Text");
    check(!syntrel_blob_decode(ctx.get(),input.data(),input.size()-1,&offset,0) && !offset,"truncated wire payload");
    auto* high=make(ctx.get(),"\xff"),*low=make(ctx.get(),"\x7f");
    auto* invalid=make(ctx.get(),"abc\xff");
    check(syntrel_blob_utf8_error_offset(invalid)==3 && syntrel_blob_utf8_error_offset(low)==UINT64_MAX,"UTF-8 invalid sequence offset");
    check(syntrel_blob_compare(high,low)>0 && syntrel_blob_compare(value,value)==0,"unsigned lexicographic compare");
}
void decode_ranges() {
    auto ctx=context(64,64);
    auto* raw=make(ctx.get(),"\xff" "Aé😀" "\xff");
    uint64_t error=0;
    for (uint64_t start=0;start<=raw->view().size();++start) {
        for (auto size=raw->view().size()-start;;--size) {
            auto bytes=raw->view().substr(start,size);
            auto scan=lang::utf8::scan(bytes);
            auto* text=syntrel_blob_decode_range(ctx.get(),raw,start,size,&error);
            if (scan.error) check(!text && error==*scan.error,"relative UTF-8 error");
            else {
                check(text && error==UINT64_MAX && text->view()==bytes &&
                      syntrel_blob_scalar_length(text)==scan.scalars,"exact UTF-8 subrange");
                check(!syntrel_blob_release_one(ctx.get(),text),"release decoded range");
            }
            check(syntrel_blob_live(ctx.get())==raw->view().size(),"decode range live bytes");
            if (!size) break;
        }
    }
    check(!syntrel_blob_decode_range(ctx.get(),raw,1,UINT64_MAX,&error) && error==UINT64_MAX &&
          syntrel_blob_status(ctx.get())==SYNTREL_BAD_ARGUMENT,"decode rejects oversized range");
    auto tight=context(8,8);
    auto* partial=make(tight.get(),"aé😀z");
    check(!syntrel_blob_decode_range(tight.get(),partial,1,1,&error) && error==0,
          "invalid prefix does not reserve output");
    check(!syntrel_blob_decode_range(tight.get(),partial,1,2,&error) && error==UINT64_MAX &&
          syntrel_blob_status(tight.get())==SYNTREL_BLOB_MEMORY,"valid subrange obeys live budget");
    auto* whole=make(ctx.get(),"aé😀z");
    auto* alias=syntrel_blob_decode_range(ctx.get(),whole,0,8,&error);
    check(alias==whole && error==UINT64_MAX && !syntrel_blob_release_one(ctx.get(),whole) &&
          alias->view()=="aé😀z" && !syntrel_blob_release_one(ctx.get(),alias),"retain valid full range");
}
void contiguous_slices() {
    for (bool text:{false,true}) {
        auto ctx=context(8,16);
        auto* source=make(ctx.get(),"aé😀z",text);
        auto* alias=syntrel_blob_slice(ctx.get(),source,7,0,text?4:8,1,text);
        check(alias && alias==source && syntrel_blob_live(ctx.get())==16 &&
              syntrel_blob_peak(ctx.get())==16,"full slice charges both owners");
        check(!syntrel_blob_slice(ctx.get(),source,0,0,0,0,text) &&
              syntrel_blob_status(ctx.get())==SYNTREL_BLOB_MEMORY &&
              syntrel_blob_live(ctx.get())==16,"full slice obeys live budget");
        check(!syntrel_blob_release_one(ctx.get(),source) && alias->view()=="aé😀z" &&
              !syntrel_blob_release_one(ctx.get(),alias) && !syntrel_blob_live(ctx.get()),
              "full slice survives source release");
    }
    auto ctx=context(64,128);
    for (unsigned n=1;n<=17;++n) for (unsigned pos=0;pos<n;++pos) {
        for (unsigned byte=0;byte<=255;++byte) {
            // Invalid bytes just outside the range must not affect its count.
            std::string raw(n+2,'a');
            raw.front()=raw.back()=static_cast<char>(0xff);
            raw[1+pos]=static_cast<char>(byte);
            auto* input=make(ctx.get(),raw);
            auto* part=syntrel_blob_slice(ctx.get(),input,3,1,n+1,0,0);
            check(part && part->view()==raw.substr(1,n),"exact contiguous byte range");
            auto cached=byte<128 && n>=3 && n<=16;
            check(part->cached_scalars()==(cached?n:UINT64_MAX),"only ASCII slices prefill count");
            check(syntrel_blob_utf8_error_offset(part)==(byte<128?UINT64_MAX:pos),
                  "high bytes still pass through UTF-8 validation");
            check(!syntrel_blob_release_pair(ctx.get(),input,part),"release byte range");
        }
    }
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
        auto live=syntrel_blob_live(ctx.get());
        for (int i=-1;i<=n;++i)
            check(syntrel_blob_index(input,i,text)==(i>=0&&i<n?codes[i]:UINT32_MAX),"index oracle");
        check(syntrel_blob_index(input,INT64_MAX,text)==UINT32_MAX,"oversized index");
        for (unsigned mask=0;mask<8;++mask)
        for (int a=-1;a<=n+1;++a) for (int b=-1;b<=n+1;++b)
        for (int64_t step:std::vector<int64_t>{-3,-1,0,1,2,INT64_MAX,INT64_MIN}) {
            auto stride=(mask&4)?step:1;
            int start=(mask&1)?a:(stride<0?n-1:0);
            int stop=(mask&2)?b:(stride<0?-1:n);
            int status=SYNTREL_OK;
            if (!stride) status=SYNTREL_SLICE_STEP;
            else if (((mask&1)&&(a<0||a>n||(stride<0&&a==n)))||
                     ((mask&2)&&(b<0||b>n))) status=SYNTREL_SLICE_BOUNDS;
            std::string expected;
            if (status==SYNTREL_OK) {
                // For the tiny oracle domain clamp a huge step beyond the
                // length. This avoids signed overflow even at INT64_MIN.
                auto delta=stride>n+1?n+1:stride<-(n+1)?-(n+1):stride;
                for (int64_t i=start;stride>0?i<stop:i>stop;i+=delta) expected+=pieces.at(i);
            }
            auto* result=syntrel_blob_slice(ctx.get(),input,mask,a,b,step,text);
            if (status!=SYNTREL_OK) {
                check(!result && syntrel_blob_status(ctx.get())==status,"slice typed failure");
                check(syntrel_blob_live(ctx.get())==live,"invalid slice does not allocate");
                continue;
            }
            check(result && syntrel_blob_byte_length(result)==expected.size(),"slice oracle size");
            if (text) check(syntrel_blob_scalar_length(result)==lang::utf8::scalar_count(expected),
                            "slice scalar count matches decoded bytes");
            std::vector<uint8_t> wire(8+expected.size());
            check(syntrel_blob_encode(result,wire.data(),wire.size())==SYNTREL_OK &&
                std::string(wire.begin()+8,wire.end())==expected,"slice oracle data");
            check(syntrel_blob_transfer(ctx.get(),nullptr,0,&result,1)==SYNTREL_OK &&
                syntrel_blob_live(ctx.get())==live,"slice released");
        }
        check(syntrel_blob_transfer(ctx.get(),nullptr,0,&input,1)==SYNTREL_OK &&
            !syntrel_blob_live(ctx.get()),"input released");
    }
    for (uint32_t c:{0u,0x7fu,0x80u,0x7ffu,0x800u,0xd7ffu,0xe000u,0x10ffffu}) {
        auto* value=syntrel_blob_from_scalar(ctx.get(),c);
        check(value && syntrel_blob_index(value,0,true)==c && syntrel_blob_scalar_length(value)==1,"scalar roundtrip");
        check(syntrel_blob_transfer(ctx.get(),nullptr,0,&value,1)==SYNTREL_OK,"scalar released");
    }
    for (uint32_t c:{0xd800u,0xdfffu,0x110000u,UINT32_MAX})
        check(!syntrel_blob_from_scalar(ctx.get(),c) && syntrel_blob_status(ctx.get())==SYNTREL_INTERNAL,"invalid scalar rejected");
    auto* malformed=make(ctx.get(),"\xff");
    check(!syntrel_blob_slice(ctx.get(),malformed,0,0,0,0,1) &&
        syntrel_blob_status(ctx.get())==SYNTREL_BAD_ARGUMENT,"invalid binary input rejected for Text slice");
    auto small=context(4,4);
    auto* input=make(small.get(),"😀",true);
    check(!syntrel_blob_slice(small.get(),input,0,0,0,0,1) &&
        syntrel_blob_status(small.get())==SYNTREL_BLOB_MEMORY,"slice preflights live charge");
    auto short_value=context(3,16);
    check(!syntrel_blob_from_scalar(short_value.get(),0x1f600) &&
        syntrel_blob_status(short_value.get())==SYNTREL_BLOB_BYTES,"scalar preflights encoded size");
}

void fields() {
    {
        auto ctx=context(16,6);
        auto* raw=make(ctx.get(),"a猫",true);
        syntrel_blob* part=raw;
        check(syntrel_blob_text_slice(ctx.get(),raw,1,4,&part)==SYNTREL_BLOB_MEMORY &&
              !part && syntrel_blob_live(ctx.get())==4,"slice allocation failure is not None");
        for (auto [start,stop]:std::vector<std::pair<uint64_t,uint64_t>>{{2,2},{2,4},{0,3},{4,1},{0,UINT64_MAX}}) {
            part=raw;
            check(!syntrel_blob_text_slice(ctx.get(),raw,start,stop,&part) && !part &&
                  syntrel_blob_live(ctx.get())==4,"invalid byte range returns None without allocation");
        }
        check(!syntrel_blob_text_slice(ctx.get(),raw,4,4,&part) && part &&
              !syntrel_blob_byte_length(part) && syntrel_blob_live(ctx.get())==5,"empty slice at EOF");
        syntrel_blob* refs[]={raw,part};
        check(!syntrel_blob_transfer(ctx.get(),nullptr,0,refs,2) && !syntrel_blob_live(ctx.get()),"release slice and input");
    }
    {
        auto ctx=context(16,6);
        auto* raw=make(ctx.get(),"abc",true);
        auto* same=syntrel_blob_trim(ctx.get(),raw);
        check(raw && same==raw && syntrel_blob_live(ctx.get())==6,"unchanged trim shares storage");
        check(!syntrel_blob_trim(ctx.get(),raw) && syntrel_blob_status(ctx.get())==SYNTREL_BLOB_MEMORY &&
              syntrel_blob_live(ctx.get())==6,"unchanged trim still charges a reference");
        syntrel_blob* refs[]={raw,same};
        check(!syntrel_blob_transfer(ctx.get(),nullptr,0,refs,2) && !syntrel_blob_live(ctx.get()),"trim releases aliases");
        auto* padded=make(ctx.get()," ab ",true);
        auto* part=syntrel_blob_trim(ctx.get(),padded);
        check(part && part!=padded && syntrel_blob_byte_length(part)==2 &&
              syntrel_blob_live(ctx.get())==6,"trim charges only the retained range");
        syntrel_blob* both[]={padded,part};
        check(!syntrel_blob_transfer(ctx.get(),nullptr,0,both,2) && !syntrel_blob_live(ctx.get()),"trim releases range");
    }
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
        check(syntrel_blob_text_bounds_wide(v,0,1,&stop)==begin && stop==last,"wide trim bounds");
        check(syntrel_blob_previous_field(v,data.size(),&stop)==last-4 && stop==last,"last field");
        check(syntrel_blob_previous_field(v,last-4,&stop)==begin && stop==end,"previous field");
        for (auto offset:{uint64_t(0),uint64_t(begin),uint64_t(begin+1),uint64_t(last-1),UINT64_MAX})
            check(syntrel_blob_previous_field(v,offset,&stop)==0 && stop==0,"invalid boundary or no previous field");
        auto packed=[](uint64_t a,uint64_t b){return (a<<32)|b;};
        check(syntrel_blob_text_bounds(v,0,1)==packed(begin,last),"trim bounds");
        check(syntrel_blob_text_bounds(v,0,0)==packed(begin,end),"first field");
        check(syntrel_blob_text_bounds(v,end,0)==packed(last-4,last),"next field");
        for (auto offset:{uint64_t(begin+1),uint64_t(last),uint64_t(data.size()),UINT64_MAX})
            check(syntrel_blob_text_bounds(v,offset,0)==packed(data.size(),data.size()),"invalid boundary or no field");
        check(syntrel_blob_live(ctx.get())==data.size() && syntrel_blob_peak(ctx.get())==data.size(),"zero payload allocation");
    }
}
void reserved_concat() {
    for (bool prepend:{false,true}) {
        auto ctx=context(1024,4096);
        auto* c=ctx.get();
        auto seed=make(c,"!",true),part=make(c,"я",true);
        auto extend=[&](syntrel_blob* old) {
            return syntrel_blob_concat_reserved(c,prepend?part:old,prepend?old:part,1,7,prepend);
        };
        auto first=extend(seed);
        check(first && first->view()==(prepend?"я!":"!я") && syntrel_blob_scalar_length(first)==2,"first reserved view");
        check(!syntrel_blob_retain_one(c,first),"retain old version");
        auto detached=extend(first);
        check(detached && !syntrel_blob_shares_storage(first,detached),"pinned input falls back");
        check(!syntrel_blob_release_one(c,first) && !syntrel_blob_release_one(c,detached),"drop aliases");
        auto second=extend(first);
        check(second && syntrel_blob_shares_storage(first,second) && second->view()==(prepend?"яя!":"!яя") &&
              syntrel_blob_scalar_length(second)==3 && syntrel_blob_scalar_length(first)==2,"extend without changing old view");
        auto fork=extend(first);
        check(fork && !syntrel_blob_shares_storage(first,fork) && fork->view()==second->view(),"overlapping branch detaches");
        check(!syntrel_blob_release_one(c,first),"retire earlier view");
        auto final=extend(second);
        check(final && syntrel_blob_shares_storage(second,final) && final->view()==(prepend?"яяя!":"!яяя") &&
              syntrel_blob_scalar_length(final)==4 && syntrel_blob_scalar_length(second)==3,"finish reserved view");
        for (auto v:{seed,part,second,fork,final}) check(!syntrel_blob_release_one(c,v),"release reserved result");
        check(!syntrel_blob_live(c),"release logical charges");
    }
    auto ctx=context(100000,500000);
    auto c=ctx.get();
    auto seed=make(c,std::string(65536,'a')),suffix=make(c,"b");
    auto first=syntrel_blob_concat_reserved(c,seed,suffix,65536,65540,0);
    syntrel_blob* slice=nullptr;
    check(first && !syntrel_blob_text_slice(c,first,1,65537,&slice) && slice &&
          syntrel_blob_shares_storage(first,slice),"large slice shares reserved storage");
    auto next=syntrel_blob_concat_reserved(c,first,suffix,65536,65540,0);
    check(next && !syntrel_blob_shares_storage(first,next) && slice->view().ends_with("ab") &&
          next->view().ends_with("abb"),"large view forces copy");
    auto tight=context(64,7);
    auto a=make(tight.get(),"a"),b=make(tight.get(),"b");
    auto x=syntrel_blob_concat_reserved(tight.get(),a,b,1,64,0);
    check(x && !x->reservation && x->view()=="ab","oversized hint falls back");
    auto y=syntrel_blob_concat_reserved(tight.get(),x,b,1,64,0);
    check(y && syntrel_blob_live(tight.get())==7,"charge ordinary live bytes");
    check(!syntrel_blob_concat_reserved(tight.get(),y,b,1,64,0) &&
          syntrel_blob_status(tight.get())==SYNTREL_BLOB_MEMORY && y->view()=="abb","reject without mutation");
}
void cache_limits() {
    using lang::detail::BlobCache;
    BlobCache cache;
    auto put=[&](size_t size) {
        auto node=std::make_unique<syntrel_blob>();
        node->buffer().reserve(size);
        auto capacity=node->buffer().capacity();
        cache.put(std::move(node));
        check(cache.capacity()<=BlobCache::limit,"cached strings stay within the shared budget");
        return capacity;
    };
    auto large=put(384);
    auto small=put(256);
    auto chosen=cache.take(256);
    check(chosen && chosen->buffer().capacity()==small && cache.capacity()==large,"smallest fitting buffer");
    check(!cache.take(1) && !cache.take(64) && !cache.take(UINT64_MAX),"reject disproportionate sizes");
    auto oversized=put(BlobCache::limit+1);
    check(oversized>BlobCache::limit && cache.capacity()==large,"oversized release preserves the cache");
    auto remaining=cache.take(384);
    check(remaining && !cache.capacity(),"taking the last buffer resets accounting");
    auto first=put(64);
    auto second=put(128);
    auto third=put(192);
    auto fourth=put(256);
    auto fifth=put(320);
    check(cache.capacity()==second+third+fourth+fifth && first<second,"fifth buffer evicts oldest");
    auto big=put(1792);
    check(cache.capacity()==big && !cache.take(128),"one release can evict several buffers");
    auto only=cache.take(1792);
    check(only && !cache.capacity(),"eviction leaves no stale charge");
    size_t kept=0;
    for (unsigned i=0;i<4;++i) {
        auto capacity=put(512);
        kept=std::min(kept+1,BlobCache::limit/capacity);
        check(cache.capacity()==kept*capacity,"account for string capacity including rounding");
    }
}
void reuse() {
    auto owner=context(4096,8192);
    auto* c=owner.get();
    auto* anchor=make(c,"live");
    check(anchor && syntrel_blob_retain_one(c,anchor)==0,"keep shared anchor");
    auto drop=[&](syntrel_blob* v){check(v && syntrel_blob_release_one(c,v)==0,"drop temporary");};
    for (unsigned round=0;round<8;++round) {
        std::vector<syntrel_blob*> nodes;
        for (int i=0;i<48;++i) nodes.push_back(make(c,"old bytes"));
        for (int parity:{1,0})
            for (size_t i=parity;i<nodes.size();i+=2) drop(nodes[i]);
        auto* empty=make(c,"");
        auto* scalar=syntrel_blob_from_scalar(c,'!');
        auto* joined=syntrel_blob_concat(c,anchor,scalar);
        check(empty && !syntrel_blob_byte_length(empty) && joined &&
              syntrel_blob_byte_length(joined)==5 && syntrel_blob_index(joined,4,0)=='!',
              "builders start with an empty string");
        drop(joined);
        drop(scalar);
        drop(empty);
        drop(make(c,std::string(4096,'x')));
        check(syntrel_blob_live(c)==8 && syntrel_blob_peak(c)==4104,"recycled storage has no live charge");
    }
    check(syntrel_blob_release_pair(c,anchor,anchor)==0 && !syntrel_blob_live(c),"release shared anchor");
    std::string source(96,'a');
    source[5]='\0';
    auto* a=make(c,source);
    auto* b=make(c,source);
    for (int i=0;i<32;++i) {
        drop(make(c,std::string(200,'z')));
        auto* joined=syntrel_blob_concat(c,a,b);
        check(joined && syntrel_blob_byte_length(joined)==192 &&
              std::string_view(reinterpret_cast<const char*>(syntrel_blob_data(joined)),192)==source+source,
              "recycled heap storage starts empty and preserves embedded zeros");
        drop(joined);
    }
    drop(a);
    drop(b);
    check(!syntrel_blob_live(c),"cached heap storage has no live references");
    auto tight=context(256,256);
    auto* seed=make(tight.get(),std::string(256,'z'));
    check(seed && !syntrel_blob_release_one(tight.get(),seed),"seed heap cache");
    auto* held=make(tight.get(),"x");
    check(held && !make(tight.get(),std::string(256,'q')) &&
          syntrel_blob_status(tight.get())==SYNTREL_BLOB_MEMORY && syntrel_blob_live(tight.get())==1,
          "cached heap storage cannot bypass the live limit");
    auto small=context(8,6);
    c=small.get();
    auto* text=make(c,"a:bb");
    auto* sep=make(c,":");
    syntrel_blob *left=nullptr,*right=nullptr;
    for (int i=0;i<4;++i)
        check(syntrel_blob_split_once(c,text,sep,0,&left,&right)==SYNTREL_BLOB_MEMORY &&
              !left && !right && syntrel_blob_live(c)==5,"rollback first split field");
    drop(sep);
    auto* pair=make(c,"ok");
    check(pair && syntrel_blob_live(c)==6 && !make(c,""),"reuse still checks the budget");
    drop(pair);
    drop(text);
}
void cursor() {
    auto ctx=context(1024,1024);
    auto* value=make(ctx.get(),"aé😀",true);
    uint64_t offset=0;
    for (auto [scalar,next]:std::vector<std::pair<uint32_t,uint64_t>>{{'a',1},{0xe9,3},{0x1f600,7}}) {
        uint64_t stop=0;
        check(syntrel_blob_text_next_wide(value,offset,&stop)==scalar && stop==next,"wide UTF-8 cursor");
        auto packed=syntrel_blob_text_next(value,offset);
        check((packed&((1u<<21)-1))==scalar && (packed>>21)==next,"UTF-8 byte cursor next");
        offset=next;
    }
    for (auto invalid:{uint64_t(2),uint64_t(4),uint64_t(6),uint64_t(7),UINT64_MAX})
        check(syntrel_blob_text_next(value,invalid)==UINT64_MAX,"boundary and EOF checked");
    uint64_t unchanged=42;
    check(syntrel_blob_text_next_wide(value,2,&unchanged)==UINT32_MAX && unchanged==42,"wide invalid cursor");
    auto* malformed=make(ctx.get(),"\xf0\x9f",false);
    check(syntrel_blob_text_next(malformed,0)==UINT64_MAX,"truncated raw bytes defensive cursor");
    check(syntrel_blob_text_next(malformed,1)==UINT64_MAX,"continuation defensive cursor");
    check(syntrel_blob_transfer(ctx.get(),nullptr,0,&value,1)==0,"release cursor source");
    check(syntrel_blob_transfer(ctx.get(),nullptr,0,&malformed,1)==0,"release malformed cursor source");
}

}
int main() {
    try {integer_text();unicode();scalar_cache();json_strings();storage_boundary();large_ranges();ascii_comparison();byte_range();find_bytes();find_any();adopt();record_transfers();direct_transfers();single_transfers();ownership();encoding();decode_ranges();contiguous_slices();sequences();fields();reserved_concat();cache_limits();reuse();cursor();std::cout<<"Text/Bytes runtime: "<<checks<<" checks, 0 failures\n";}
    catch (const std::exception& e) {std::cerr<<"FAILED: "<<e.what()<<'\n';return 1;}
}
