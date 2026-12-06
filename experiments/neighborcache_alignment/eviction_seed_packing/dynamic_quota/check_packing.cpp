#include "seed_page_packer.h"
#include <cassert>
#include <set>
#include <vector>
struct Fragment {uint64_t origin_query; std::vector<uint32_t> ids;};
using Result=std::vector<std::vector<int>>;
Result pack(const std::vector<Fragment>& pieces) {
    diskann::SeedPagePacker<const Fragment*,10> packer(10);
    Result result;
    std::set<const Fragment*> seen;
    auto collect=[&](const auto& page,unsigned used) {
        std::set<uint32_t> ids;
        std::vector<int> members;
        for (auto* piece:page) {
            assert(seen.insert(piece).second);
            ids.insert(piece->ids.begin(),piece->ids.end());
            members.push_back(int(piece-pieces.data()));
        }
        assert(ids.size()==used && used>0 && used<=10);
        result.push_back(members);
    };
    for (const auto& f:pieces) packer.push(&f,f.ids.size(),collect);
    packer.finish(collect);
    packer.finish(collect);
    assert(packer.empty() && seen.size()==pieces.size());
    return result;
}
int main(){
 const Fragment a{1,{1,2,3,4,5,6}}, b{2,{7,8,9,10,11,12}}, c{2,{13,14,15,16}}, d{1,{17,18,19,20}};
 assert((pack({a,b,c,d})==Result{{1,2},{0,3}}));
 auto b2=b; b2.origin_query=1; auto c2=c; c2.origin_query=1;
 assert((pack({a,b2,c2,d})==Result{{0,2},{1,3}}));
 // Both open pages have room. The page with this query wins even if less full.
 const Fragment seven{1,{1,2,3,4,5,6,7}}, four{2,{8,9,10,11}}, two{2,{12,13}};
 assert((pack({seven,four,two})==Result{{0},{1,2}}));
 // Neither fits. Flush the fuller candidate, then place the incoming fragment.
 const Fragment eight{3,{20,21,22,23,24,25,26,27}};
 assert((pack({seven,four,eight})==Result{{0},{2},{1}}));
 // Duplicates across fragments consume one slot per distinct node.
 const Fragment overlaps{1,{2,3,4,5,6,7,8,9,10}};
 assert((pack({a,overlaps})==Result{{0,1}}));
}
