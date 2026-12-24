#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <vector>
namespace diskann::rank_page {
constexpr unsigned width=320, offset=220, fragment_size=12, block=4096, magic=0x35474c44;
constexpr uint32_t flag=0x80000000U, packed=0x40000000U, small=0x20000000U;
inline uint32_t header(const char* p){uint32_t v; std::memcpy(&v,p,4);return v;}
inline void put(char* p,uint32_t v){std::memcpy(p,&v,4);}
inline unsigned get16(const char* p){uint16_t v;std::memcpy(&v,p,2);return v;}
inline void put16(char* p,uint16_t v){std::memcpy(p,&v,2);}
inline bool has(const char* p){return header(p)&flag;}
inline unsigned priority(const char* p){return (header(p)>>8)&255;}
inline unsigned compressed(unsigned n){return 4+4*((27*n+31)/32);}
inline const char* coords(const char* p){
    auto h=header(p);return p+((h&small)?compressed(h&255):offset);
}
inline unsigned slots(){
    const auto* s=std::getenv("MERIT_SLOTS");
    unsigned n=s?std::stoul(s):0;
    if(n<13 || n>15)throw std::invalid_argument("expected 13,14 or 15");
    return n;
}
enum class Policy {First,Role,Internal,History,Combo,PQ};
struct Config {
    Policy policy;
    bool dense;
    std::vector<unsigned char> history;
    Config(){
        auto* s=std::getenv("MERIT_SELECT");auto* fmt=std::getenv("MERIT_LAYOUT");
        if(!s || !fmt)throw std::invalid_argument("missing page settings");
        if(!std::strcmp(s,"first"))policy=Policy::First;
        else if(!std::strcmp(s,"internal"))policy=Policy::Internal;
        else if(!std::strcmp(s,"role"))policy=Policy::Role;
        else if(!std::strcmp(s,"combo"))policy=Policy::Combo;
        else if(!std::strcmp(s,"pq"))policy=Policy::PQ;
        else if(!std::strcmp(s,"history")){
            policy=Policy::History;
            auto* path=std::getenv("MERIT_HISTORY");
            if(!path)throw std::invalid_argument("no history");
            std::ifstream in(path,std::ios::binary|std::ios::ate);
            if(!in || in.tellg()<=0 || in.tellg()>33554432)throw std::runtime_error("invalid history size");
            history.resize(in.tellg());in.seekg(0);in.read(reinterpret_cast<char*>(history.data()),history.size());
            if(!in)throw std::runtime_error("bad history");
        }else throw std::invalid_argument("bad policy");
        dense=!std::strcmp(fmt,"dense");
        if(!dense && std::strcmp(fmt,"fixed")) throw std::invalid_argument("bad layout");
    }
    unsigned score(unsigned id,bool leaf,unsigned depth,unsigned ordinal,unsigned pq,bool top10) const {
        const auto late=std::min(ordinal,63u);
        const auto deep=std::min(depth,15u);
        switch(policy){
            case Policy::First:return 1;
            case Policy::Internal:return 1+128*(!leaf)+4*deep+late;
            case Policy::Role:return 1+128*leaf+4*deep+late;
            case Policy::History:return 1+((history.at(id/4)>>(2*(id%4)))&3);
            case Policy::PQ:return 1+64-std::min(pq,64u);
            case Policy::Combo:return 1+32*leaf+2*deep+late/2+2*(48-std::min(pq,48u))+56*top10;
        }
        throw std::logic_error("invalid selection");
    }
};
inline const Config& config(){static const Config c;return c;}
// A mutable fragment retains the 320-byte staging format. Long lists are
// 27-bit packed for a carried vector, and every dense sealed list uses 27 bits.
inline void pack(char* dst,const char* ids,unsigned n){
    uint64_t a=0;unsigned bits=0;
    for(unsigned i=0;i<n;++i){
        auto v=header(ids+4*i);
        if(v>=(1u<<27))throw std::logic_error("ID exceeds 27 bits");
        a|=uint64_t(v)<<bits;bits+=27;
        while(bits>=8){*dst++=char(a);a>>=8;bits-=8;}
    }
    if(bits)*dst=char(a);
}
inline void attach(char* p,const char* xyz,unsigned dim){
    auto n=header(p);
    if(n>64 || dim>100)throw std::logic_error("bad attachment");
    if(n>54){pack(p+4,p+4,n);n|=packed;}
    put(p,n|flag|(1u<<8));std::memcpy(p+offset,xyz,dim);
}
inline uint32_t* list(char* p,uint32_t* out){
    auto h=header(p);const unsigned n=h&255;
    if(n>64)throw std::logic_error("bad degree");
    if(!(h&packed) && !has(p))return reinterpret_cast<uint32_t*>(p);
    out[0]=n;
    if(!(h&packed)){std::memcpy(out+1,p+4,n*4);return out;}
    unsigned pos=4,bits=0;uint64_t a=0;
    for(unsigned i=0;i<n;++i){
        while(bits<27){a|=uint64_t(uint8_t(p[pos++]))<<bits;bits+=8;}
        out[1+i]=uint32_t(a)&0x7ffffff;a>>=27;bits-=27;
    }
    return out;
}
// The last 12 bytes store magic, member/fragment counts, vector bitmap
// and format. The variable layout also has 16-bit aligned record offsets.
inline const char* at(const char* data,unsigned i){
    const char* end=data+block-12;
    if(header(end)!=magic || i>=get16(end+4))throw std::logic_error("bad page");
    unsigned pos=get16(end+10)?get16(end-2*(i+1)):offset*i+100*__builtin_popcount(get16(end+8)&((1u<<i)-1));
    if(pos+4>block || pos%4)throw std::logic_error("bad offset");
    return data+pos;
}
inline void restore(char* dst,const char* src,unsigned dim){
    uint32_t scratch[65];
    auto* p=list(const_cast<char*>(src),scratch);
    std::memcpy(dst,p,4*(p[0]+1));
    if(has(src)){attach(dst,coords(src),dim);put(dst,(header(dst)&~0xff00u)|(priority(src)<<8));}
}
inline char* metadata(char* data,unsigned n,unsigned k){
    return data+block-12-4*n-8*k-(config().dense?2*n:0);
}
inline void seal(char* data,unsigned n,unsigned k,const char* const* members,unsigned dim){
    auto* end=data+block-12;
    const bool dense=config().dense;
    put(end,magic);put16(end+4,n);put16(end+6,k);put16(end+10,dense);
    const unsigned room=unsigned(metadata(data,n,k)-data);
    unsigned used=0,available=0,order[15],sizes[15];
    for(unsigned i=0;i<n;i++){
        auto* src=members[i]; auto h=header(src);
        unsigned degree=h&255;
        if(degree>64)throw std::logic_error("invalid source");
        sizes[i]=dense?compressed(degree):offset;
        used+=sizes[i];
        if(!has(src))continue;
        unsigned j=available++;
        while(j && priority(members[order[j-1]])<priority(src)){
            order[j]=order[j-1];--j;
        }
        order[j]=i;
    }
    if(used>room)throw std::logic_error("adjacency overflow");
    unsigned keep=std::min(available,(room-used)/100),mask=0;
    for(unsigned j=0;j<keep;j++)mask|=1u<<order[j];
    put16(end+8,mask);
    unsigned pos=0;
    for(unsigned i=0;i<n;i++){
        if(dense)put16(end-2*(i+1),pos);
        auto* src=members[i];auto h=header(src);unsigned degree=h&255;
        bool take=mask&(1u<<i),encode=dense || degree>54;
        put(data+pos,degree|(take?(flag|(priority(src)<<8)):0)|(dense?small:0)|(encode?packed:0));
        if(encode && !(h&packed))pack(data+pos+4,src+4,degree);
        else std::memcpy(data+pos+4,src+4,encode?(degree*27+7)/8:4*degree);
        pos+=sizes[i];
        if(take){std::memcpy(data+pos,src+offset,dim);pos+=100;}
    }
    if(pos>room)throw std::logic_error("sealed page overflow");
}
}
