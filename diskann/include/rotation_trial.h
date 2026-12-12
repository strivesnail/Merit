#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <string>

namespace rotation_trial {
using Clock=std::chrono::steady_clock;
inline uint64_t now(){return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();}
constexpr uint64_t epoch_ns=3000000000ULL, guard_ns=300000000ULL;
inline std::atomic<uint64_t> start_ns{0};
inline int fixed=0;
inline void begin(){
 const char *s=std::getenv("MERIT_ROTATE_MODE"); fixed=s && std::string(s)=="mixed" ? -1 : (s?std::atoi(s):0);
 start_ns.store(now(),std::memory_order_release);
}
inline int arm(uint64_t epoch){
 if(fixed>=0)return fixed;
 constexpr int permutations[][3]={{0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}};
 uint64_t word=(epoch/3+512)*0x9e3779b97f4a7c15ULL;
 word=(word^(word>>30))*0xbf58476d1ce4e5b9ULL;
 word=(word^(word>>27))*0x94d049bb133111ebULL;
 return 1+permutations[(word^(word>>31))%6][epoch%3];
}
inline thread_local uint64_t queue_wait_ns=0, merge_pages=0;
inline uint64_t slice_ns(int mode){ return mode==1 ? 2000000ULL : mode==2 ? 4000000ULL : 8000000ULL; }
struct Histogram{std::array<uint32_t,1001> all{},d7{};};
struct History{std::map<unsigned,Histogram> windows;unsigned current=~0u;Histogram *bins=nullptr;};
inline std::array<std::unique_ptr<History>,64> histories;
inline std::atomic<unsigned> next_id{0};
inline void record(uint64_t a,uint64_t z,bool d7){
 auto anchor=start_ns.load(std::memory_order_acquire);
 if(!anchor||a<anchor)return;
 a-=anchor;z-=anchor;auto e=a/epoch_ns;
 if(a%epoch_ns<guard_ns||z/epoch_ns!=e)return;
 static thread_local History *h=nullptr;
 if(!h){auto id=next_id.fetch_add(1);auto &p=histories.at(id);p=std::make_unique<History>();h=p.get();}
 if(h->current!=e){h->current=e;h->bins=&h->windows[e];}
 auto idx=std::min<uint64_t>(1000,(z-a)/5000);
 ++h->bins->all[idx];if(d7)++h->bins->d7[idx];
}
inline std::atomic<uint64_t> written[4096][3]{};
inline void count_writes(unsigned even,unsigned odd){
 auto anchor=start_ns.load();if(!anchor)return;
 auto elapsed=now()-anchor;auto e=elapsed/epoch_ns;
 if(e<4096 && elapsed%epoch_ns>=guard_ns){if(even)written[e][0].fetch_add(even,std::memory_order_relaxed);if(odd)written[e][1].fetch_add(odd,std::memory_order_relaxed);
 int m=arm(e);if(m){auto slice=slice_ns(m);auto active=((elapsed%epoch_ns)/slice+e)&1;
 auto matching=active?odd:even;if(matching)written[e][2].fetch_add(matching,std::memory_order_relaxed);}}
}
inline void dump(uint64_t end){
 auto n=(end-start_ns.load())/epoch_ns+1;
 std::ofstream b("read-hist.csv");b<<"epoch,arm,us_lower,all,d7\n";
 std::ofstream w("written.csv");w<<"epoch,arm,even,odd,on_slot_at_completion\n";
 for(unsigned e=0;e<n && e<4096;++e){
  w<<e<<','<<arm(e)<<','<<written[e][0]<<','<<written[e][1]<<','<<written[e][2]<<'\n';Histogram sum;
  for(auto& h:histories){if(!h)continue;auto it=h->windows.find(e);if(it==h->windows.end())continue;
   for(unsigned i=0;i<=1000;++i){sum.all[i]+=it->second.all[i];sum.d7[i]+=it->second.d7[i];}}
  for(unsigned i=0;i<=1000;++i)if(sum.all[i])b<<e<<','<<arm(e)<<','<<i*5<<','<<sum.all[i]<<','<<sum.d7[i]<<'\n';
 }
}
}
