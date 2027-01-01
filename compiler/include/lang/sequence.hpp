#pragma once
#include "lang/utf8.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <utility>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <optional>

namespace lang::sequence {
// These operations leave all UTF-8 lead and continuation bytes untouched.
inline char ascii_lower(char c) {
    return c>='A' && c<='Z'?static_cast<char>(c+('a'-'A')):c;
}
inline bool eq_ignore_ascii_case(std::string_view left,std::string_view right) {
    if (left.size()!=right.size()) return false;
// Baseline i386 has no vector return ABI for the helpers below.
#if (defined(__clang__) || defined(__GNUC__)) && (!defined(__i386__) || defined(__SSE2__))
    using Block=unsigned char __attribute__((vector_size(16)));
    auto folded=[](auto bytes) {
        // Unsigned subtraction wraps bytes below 'A' outside 0..25.
        auto upper=(bytes-'A')<=('Z'-'A');
        return bytes | (std::bit_cast<decltype(bytes)>(upper) & 32);
    };
    auto equal=[&](auto a,auto b) {
        auto diff=folded(a)^folded(b);
        if constexpr (sizeof(diff)==4) return !std::bit_cast<std::uint32_t>(diff);
        else if constexpr (sizeof(diff)==8) return !std::bit_cast<std::uint64_t>(diff);
        else {
            auto halves=std::bit_cast<std::array<std::uint64_t,2>>(diff);
            return !(halves[0] | halves[1]);
        }
    };
    if (left.size()>=sizeof(Block)) {
        auto same=[&](std::size_t offset) {
            Block a,b;
            std::memcpy(&a,left.data()+offset,sizeof(a));
            std::memcpy(&b,right.data()+offset,sizeof(b));
            return equal(a,b);
        };
        // A final unaligned block may overlap the previous one but never
        // crosses the end of either view, including bounded Bytes ranges.
        auto last=left.size()-sizeof(Block);
        for (std::size_t i=0;i<last;i+=sizeof(Block)) if (!same(i)) return false;
        return same(last);
    }
    // Pack the first and last half-block into one register, even when
    // they overlap. Both loads stay inside the view.
    auto ends=[](std::string_view view,auto bytes) {
        constexpr auto half=sizeof(bytes)/2;
        std::memcpy(&bytes,view.data(),half);
        std::memcpy(reinterpret_cast<char*>(&bytes)+half,view.data()+view.size()-half,half);
        return bytes;
    };
    if (left.size()<2) return left.empty() || ascii_lower(left.front())==ascii_lower(right.front());
    using Tiny=unsigned char __attribute__((vector_size(4)));
    using Small=unsigned char __attribute__((vector_size(8)));
    if (left.size()>=8) return equal(ends(left,Block{}),ends(right,Block{}));
    if (left.size()>=4) return equal(ends(left,Small{}),ends(right,Small{}));
    return equal(ends(left,Tiny{}),ends(right,Tiny{}));
#else
    return std::equal(left.begin(),left.end(),right.begin(),
        [](char a,char b){return ascii_lower(a)==ascii_lower(b);});
#endif
}

inline bool eq_ignore_ascii_case(std::string_view left,std::string_view right,
                                 std::uint64_t start,std::uint64_t stop) {
    return start<=stop && stop<=left.size() && eq_ignore_ascii_case(left.substr(start,stop-start),right);
}

// Check the complete output before allocating it, including separators between empty parts.
template<class Part>
inline std::optional<std::size_t> join_size(std::size_t count,std::string_view separator,
                                            std::size_t limit,const Part& part,
                                            std::uint64_t* denied=nullptr,bool* minimum=nullptr) {
    std::size_t size=0;
    auto reject=[&](std::size_t bytes,bool more)->std::optional<std::size_t> {
        // Each operand fits PTRDIFF_MAX. Keep the first rejected prefix
        // without walking the rest of a potentially very large list.
        if (denied) *denied=std::uint64_t(size)+bytes;
        if (minimum) *minimum=more;
        return {};
    };
    for (std::size_t i=0;i<count;++i) {
        if (i) {
            if (separator.size()>limit-size) return reject(separator.size(),true);
            size+=separator.size();
        }
        auto bytes=part(i).size();
        if (bytes>limit-size) return reject(bytes,i+1<count);
        size+=bytes;
    }
    return size;
}
template<class Part>
inline void append_join(std::string& output,std::size_t size,std::size_t count,
                        std::string_view separator,const Part& part) {
    output.reserve(size);
    for (std::size_t i=0;i<count;++i) {
        if (i) output.append(separator);
        output.append(part(i));
    }
}

// Internal normalized arguments preserve all outcomes for bounded sequences:
// huge magnitudes saturate at INT64_MAX, never truncate or wrap.
// Absolute offset, including the start position. All 256 byte values
// (including NUL) are ordinary data. No slice or heap allocation needed.
inline std::optional<std::uint64_t> find_any_byte(std::string_view data,std::string_view needles,std::uint64_t start) {
    if (start>=data.size() || needles.empty()) return std::nullopt;
    if (needles.size()==1) {
        auto at=data.find(needles.front(),static_cast<std::size_t>(start));
        if (at==std::string_view::npos) return std::nullopt;
        return at;
    }
    bool member[256]{};
    for (unsigned char byte:needles) member[byte]=true;
    for (auto i=static_cast<std::size_t>(start);i<data.size();++i)
        if (member[static_cast<unsigned char>(data[i])]) return i;
    return std::nullopt;
}

// Absolute index of the first byte outside the set, capped at the end.
// A fixed-size lookup table keeps repeated and non-ASCII values inexpensive.
inline std::uint64_t skip_any_byte(std::string_view data,std::string_view values,std::uint64_t start) {
    if (start>=data.size()) return data.size();
    if (values.empty()) return start;
    bool member[256]{};
    for (unsigned char byte:values) member[byte]=true;
    auto i=static_cast<std::size_t>(start);
    while (i<data.size() && member[static_cast<unsigned char>(data[i])]) ++i;
    return i;
}

inline std::optional<std::uint64_t> find_any_range(std::string_view data,std::string_view values,
                                                   std::uint64_t start,std::uint64_t stop) {
    if (stop>data.size()) return std::nullopt;
    return find_any_byte(data.substr(0,stop),values,start);
}
inline std::uint64_t skip_any_range(std::string_view data,std::string_view values,
                                    std::uint64_t start,std::uint64_t stop) {
    return skip_any_byte(data.substr(0,std::min<std::uint64_t>(stop,data.size())),values,start);
}

// Two-Way substring search. The critical cut and period let us skip already
// matched bytes without allocating a table proportional to the pattern.
// The caller chooses forward or reverse iterators and handles lengths 0
// and 1. Both ranges must satisfy 2 <= m <= n.
template<class Iterator>
inline std::optional<std::size_t> two_way(Iterator data,std::size_t n,Iterator pattern,std::size_t m) {
    // Compare suffixes in each lexical order. Store the start of the maximal
    // suffix, so even the leftmost possible cut has a nonnegative index.
    auto maximal_suffix=[&](bool reverse) {
        std::size_t cut=0,candidate=1,matched=0,period=1;
        while (candidate+matched<m) {
            auto a=static_cast<unsigned char>(pattern[cut+matched]);
            auto b=static_cast<unsigned char>(pattern[candidate+matched]);
            if (a==b) {
                if (++matched==period) {candidate+=period;matched=0;}
            } else if ((a>b)!=reverse) {
                candidate+=matched+1;
                matched=0;
                period=candidate-cut;
            } else {
                cut=candidate++;
                period=1;
                matched=0;
            }
        }
        return std::pair{cut,period};
    };
    auto [cut,period]=std::max(maximal_suffix(false),maximal_suffix(true));
    std::size_t overlap=0;
    if (period<=m-cut && std::equal(pattern,pattern+cut,pattern+period)) overlap=m-period;
    else period=std::max(cut,m-cut+1);

    std::size_t known=0;
    for (std::size_t pos=0;pos<=n-m;) {
        auto i=std::max(cut,known);
        while (i<m && pattern[i]==data[pos+i]) ++i;
        if (i<m) {
            pos+=i-cut+1;
            known=0;
            continue;
        }
        // The right half matched. Verify the left half backwards, retaining
        // the overlap of a periodic pattern for the next alignment.
        i=cut;
        while (i>known && pattern[i-1]==data[pos+i-1]) --i;
        if (i<=known) return pos;
        pos+=period;
        known=overlap;
    }
    return std::nullopt;
}

// The caller has checked that a whole word fits. memcpy permits unaligned
// positions, and both words use the same byte order. No sentinel is read.
template<class Word,bool Reverse>
inline std::optional<std::uint64_t> find_word(std::string_view data,std::string_view pattern,
                                               std::size_t first,std::size_t stop) {
    constexpr auto width=sizeof(Word);
    static_assert(width==1 || width==2 || width==4);
    Word needle;
    std::memcpy(&needle,pattern.data(),width);
    auto last=stop-width;
    if constexpr (!Reverse) {
        // Skip a long prefix with no candidates in one library call.
        first=data.find(pattern.front(),first);
        if (first>last) return std::nullopt;
    }
#if (defined(__clang__) || defined(__GNUC__)) && (!defined(__i386__) || defined(__SSE2__))
    // Each lane checks a possible start, including overlapping matches.
    // The last load ends at (base + 15) + width, at most stop.
    using Block=unsigned char __attribute__((vector_size(16)));
    while (last-first>=15) {
        const auto base=Reverse?last-15:first;
        auto equal=[&](std::size_t offset) {
            Block block;
            std::memcpy(&block,data.data()+base+offset,sizeof(block));
            return block==static_cast<unsigned char>(pattern[offset]);
        };
        auto matches=equal(0);
        if constexpr (width>=2) matches&=equal(1);
        if constexpr (width==4) matches&=equal(2)&equal(3);
        std::uint64_t halves[2];
        std::memcpy(halves,&matches,sizeof(matches));
        if (halves[0] || halves[1]) {
            // Each matching start has exactly eight set bits. Locate it
            // directly instead of rescanning up to sixteen candidates.
            if constexpr (std::endian::native==std::endian::little ||
                          std::endian::native==std::endian::big) {
                auto half=Reverse ? unsigned(halves[1]!=0) : unsigned(halves[0]==0);
                auto mask=halves[half];
                auto zeros=Reverse==(std::endian::native==std::endian::little)?
                    std::countl_zero(mask):std::countr_zero(mask);
                return base+8*half+(Reverse?7-zeros/8:zeros/8);
            }
            break;
        }
        if (last-first==15) return std::nullopt;
        if constexpr (Reverse) last-=16;
        else first+=16;
    }
#endif
    for (;;) {
        auto pos=Reverse?last:first;
        Word candidate;
        std::memcpy(&candidate,data.data()+pos,width);
        if (candidate==needle) return pos;
        if (first==last) return std::nullopt;
        if constexpr (Reverse) --last;
        else ++first;
    }
}

inline std::optional<std::uint64_t> find_bytes(std::string_view data,std::string_view pattern,std::uint64_t start) {
    if (start>data.size() || pattern.size()>data.size()-start) return std::nullopt;
    if (pattern.empty()) return start;
    if (pattern.size()==1) return find_any_byte(data,pattern,start);
    if (pattern.size()==2) return find_word<std::uint16_t,false>(data,pattern,start,data.size());
    if (pattern.size()==4) return find_word<std::uint32_t,false>(data,pattern,start,data.size());
    auto tail=data.substr(start);
    auto hit=two_way(tail.begin(),tail.size(),pattern.begin(),pattern.size());
    if (!hit) return std::nullopt;
    return start+*hit;
}

// Search the prefix [0, stop). Reversing both views preserves overlapping
// matches. The returned offset is always in the original byte sequence.
inline std::optional<std::uint64_t> rfind_bytes(std::string_view data,std::string_view pattern,std::uint64_t stop) {
    if (stop>data.size() || pattern.size()>stop) return std::nullopt;
    if (pattern.empty()) return stop;
    if (pattern.size()==2) return find_word<std::uint16_t,true>(data,pattern,0,stop);
    if (pattern.size()==4) return find_word<std::uint32_t,true>(data,pattern,0,stop);
    if (pattern.size()==1) return find_word<std::uint8_t,true>(data,pattern,0,stop);
    auto prefix=data.substr(0,stop);
    auto hit=two_way(prefix.rbegin(),prefix.size(),pattern.rbegin(),pattern.size());
    if (!hit) return std::nullopt;
    return stop-pattern.size()-*hit;
}

inline std::optional<std::uint64_t> find_range(std::string_view data,std::string_view pattern,
                                               std::uint64_t start,std::uint64_t stop,bool reverse) {
    if (start>stop || stop>data.size()) return std::nullopt;
    auto window=data.substr(start,stop-start);
    // A window of exactly the pattern width has just one candidate in
    // either direction, including the empty match at an empty window.
    if (window.size()==pattern.size()) {
        if (window==pattern) return start;
        return std::nullopt;
    }
    auto hit=reverse?rfind_bytes(window,pattern,window.size()):find_bytes(window,pattern,0);
    if (!hit) return std::nullopt;
    return start+*hit;
}

inline bool matches_edge(std::string_view text,std::string_view part,bool suffix) {
    return suffix?text.ends_with(part):text.starts_with(part);
}

// Bytes may contain any octets. For Text both inputs are valid UTF-8,
// so a nonempty match always starts and ends at scalar boundaries.
inline std::optional<std::uint64_t> split_once(std::string_view text,std::string_view sep,bool last) {
    if (sep.empty()) return std::nullopt;
    return last?rfind_bytes(text,sep,text.size()):find_bytes(text,sep,0);
}

enum class Error { None, Bounds, ZeroStep };
struct Plan {
    std::int64_t first{},stride{1};
    std::uint64_t count{};
    Error error{Error::None};
};
inline Plan plan(std::uint64_t length,unsigned mask,std::int64_t start,std::int64_t stop,std::int64_t step) {
    // length is bounded by the blob implementation ceiling; INT64_MIN is
    // never passed by the compiler (normalize it to -INT64_MAX).
    auto n=static_cast<std::int64_t>(length);
    if (!(mask&4)) step=1;
    if (!step) return {0,1,0,Error::ZeroStep};
    if ((mask&1) && (start<0 || start>n)) return {0,step,0,Error::Bounds};
    if ((mask&2) && (stop<0 || stop>n)) return {0,step,0,Error::Bounds};
    if (step>0) {
        if (!(mask&1)) start=0;
        if (!(mask&2)) stop=n;
        if (start>=stop) return {start,step,0};
        return {start,step,static_cast<std::uint64_t>(1+(stop-start-1)/step)};
    }
    if (!(mask&1)) start=n-1;
    if (!(mask&2)) stop=-1;
    // A reverse start selects an actual element unless omitted.
    if ((mask&1) && start==n) return {0,step,0,Error::Bounds};
    if (start<=stop) return {start,step,0};
    auto magnitude=static_cast<std::uint64_t>(-(step+1))+1;
    return {start,step,1+static_cast<std::uint64_t>(start-stop-1)/magnitude};
}
// Plan in logical units before translating a contiguous Text range to bytes.
// The caller supplies the validated scalar count for Text or byte size for Bytes.
struct BlobPlan {
    Plan selection;
    bool scalar_stride;
};
inline BlobPlan blob_plan(std::string_view data,std::size_t units,unsigned mask,
                          std::int64_t start,std::int64_t stop,std::int64_t step) {
    auto p=plan(units,mask,start,stop,step);
    if (!p.count || units==data.size()) return {p,false};
    if (p.stride!=1) return {p,true};
    std::size_t first=0;
    for (std::int64_t i=0;i<p.first;++i) first+=utf8::width(data,first);
    std::size_t end=first;
    if (static_cast<std::uint64_t>(p.first)+p.count==units) end=data.size();
    else for (std::uint64_t i=0;i<p.count;++i) end+=utf8::width(data,end);
    return {{static_cast<std::int64_t>(first),1,end-first},false};
}
inline std::optional<std::uint32_t> index(std::string_view data,bool text,std::int64_t i) {
    if (i<0) return {};
    if (!text) {
        if (static_cast<std::uint64_t>(i)>=data.size()) return {};
        return static_cast<unsigned char>(data[static_cast<std::size_t>(i)]);
    }
    std::size_t offset=0;
    while (offset<data.size() && i) {offset+=utf8::width(data,offset);--i;}
    if (offset==data.size()) return {};
    return utf8::decode_scalar(data,offset);
}
// Internal byte cursor for linear Text traversal. Unlike scalar index,
// this touches at most four bytes. It checks boundary, width and canonical
// scalar even for a directly constructed MIR cursor or raw runtime test.
struct TextNext {std::uint32_t scalar;std::uint64_t next;};
inline std::optional<TextNext> text_next(std::string_view text,std::uint64_t offset) {
    if (offset>=text.size()) return {};
    auto at=static_cast<std::size_t>(offset);
    auto n=utf8::width(text,at);
    if (n>text.size()-at || !utf8::valid(text.substr(at,n))) return {};
    return TextNext{utf8::decode_scalar(text,at),offset+n};
}
// Unicode White_Space, independent of the host locale. Text is already
// validated. Walk forward only to the end of one field, or trim both ends.
inline bool whitespace(std::uint32_t c) {
    return (c>=9 && c<=13) || c==32 || c==133 || c==160 || c==5760 ||
        (c>=8192 && c<=8202) || c==8232 || c==8233 || c==8239 || c==8287 || c==12288;
}
// Text is already valid UTF-8. Only the two endpoints need checking.
inline bool text_byte_range(std::string_view text,std::uint64_t start,std::uint64_t stop) {
    auto boundary=[&](std::uint64_t i) {
        return i==text.size() || (static_cast<unsigned char>(text[i])&0xc0)!=0x80;
    };
    return start<=stop && stop<=text.size() && boundary(start) && boundary(stop);
}
// Only accept scalar boundaries, even for an empty pattern. A nonempty
// UTF-8 pattern can never begin or end inside another scalar.
inline std::optional<std::uint64_t> find_text_offset(std::string_view text,std::string_view pattern,
                                                      std::uint64_t bound,bool reverse) {
    if (!text_byte_range(text,bound,bound)) return std::nullopt;
    return reverse?rfind_bytes(text,pattern,bound):find_bytes(text,pattern,bound);
}
// Scan only the final field in the prefix ending at a UTF-8 boundary.
inline std::pair<std::size_t,std::size_t> previous_field(std::string_view text,std::uint64_t end) {
    if (!text_byte_range(text,end,end)) return {0,0};
    auto stop=static_cast<std::size_t>(end);
    auto start=stop;
    while (start>0) {
        auto at=utf8::previous(text,start);
        if (utf8::width(text,at)!=start-at) return {0,0};
        if (whitespace(utf8::decode_scalar(text,at))) {
            if (start!=stop) break;
            stop=at;
        }
        start=at;
    }
    return {start,stop};
}
inline std::pair<std::size_t,std::size_t> text_bounds(std::string_view text,std::uint64_t offset,bool trim) {
    auto limit=text.size();
    if (offset>=limit || (static_cast<unsigned char>(text[offset])&0xc0)==0x80) return {limit,limit};
    auto start=static_cast<std::size_t>(offset);
    while (start<limit) {
        auto width=utf8::width(text,start);
        if (width>limit-start) return {limit,limit};
        if (!whitespace(utf8::decode_scalar(text,start))) break;
        start+=width;
    }
    if (!trim) {
        auto stop=start;
        while (stop<limit) {
            auto width=utf8::width(text,stop);
            if (width>limit-stop) return {limit,limit};
            if (whitespace(utf8::decode_scalar(text,stop))) break;
            stop+=width;
        }
        return {start,stop};
    }
    while (limit>start) {
        auto last=utf8::previous(text,limit);
        if (last<start || utf8::width(text,last)!=limit-last) return {text.size(),text.size()};
        if (!whitespace(utf8::decode_scalar(text,last))) break;
        limit=last;
    }
    return {start,limit};
}
// Enumerate selected scalar/byte spans, O(input length) with no offset
// vector and no allocation. On the second pass, emit exact encoded bytes.
template<class Visit>
void walk(std::string_view data,bool text,const Plan& p,const Visit& visit) {
    if (!p.count) return;
    if (!text) {
        if (p.stride==1) {
            visit(data.substr(static_cast<std::size_t>(p.first),static_cast<std::size_t>(p.count)));
            return;
        }
        auto index=p.first;
        for (std::uint64_t i=0;i<p.count;++i) {
            visit(data.substr(static_cast<std::size_t>(index),1));
            if (i+1<p.count) index+=p.stride;
        }
        return;
    }
    std::size_t offset=0;
    for (std::int64_t i=0;i<p.first;++i) offset+=utf8::width(data,offset);
    for (std::uint64_t i=0;i<p.count;++i) {
        visit(data.substr(offset,utf8::width(data,offset)));
        if (i+1==p.count) break;
        if (p.stride>0) for (std::int64_t j=0;j<p.stride;++j) offset+=utf8::width(data,offset);
        else for (std::int64_t j=0;j>p.stride;--j) offset=utf8::previous(data,offset);
    }
}
inline std::size_t output_size(std::string_view data,bool text,const Plan& p) {
    if (!text) return static_cast<std::size_t>(p.count);
    std::size_t size=0;
    walk(data,text,p,[&](auto piece){size+=piece.size();});
    return size;
}
}
