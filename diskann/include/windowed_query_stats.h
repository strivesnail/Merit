#pragma once

#include "percentile_stats.h"
#include <zstd.h>
#include <algorithm>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <vector>

namespace merit_benchmark {
using diskann::QueryStats;

// Save scalar fields by name. QueryStats also owns vectors when detailed path
// recording is enabled; those runs keep the original objects for replay.
#define MERIT_STAT_FIELDS(X) \
    X(total_us) X(io_us) X(cpu_us) X(n_4k) X(n_8k) X(n_12k) X(n_ios) \
    X(n_unique_sectors) X(n_unique_neighborcache_sectors) X(read_size) \
    X(n_cmps_saved) X(n_cmps) X(n_cache_hits) X(n_hops) X(n_sector_cache_hits) \
    X(n_replica_reads) X(n_disk_reads) X(n_neighborcache_disk_reads) \
    X(n_neighborcache_dyn_hits) X(n_neighborcache_prefetch_hits) X(n_neighborcache_dcache_seed_hits) \
    X(n_neighborcache_dcache_demand_probes) X(n_neighborcache_dcache_demand_hits) X(n_beam_lookups) \
    X(n_neighborcache_dyn_disk_reads) X(sum_abs_sector_jump) X(n_sector_jump_samples) \
    X(n_sector_jump_le8) X(max_sector_jump) X(sum_intra_batch_spread) X(n_intra_batch_spread_samples) \
    X(n_disk_read_batches) X(sum_batch_io_us) X(n_batches_size1) X(sum_batch_us_size1) \
    X(n_batches_size2) X(sum_batch_us_size2) X(n_batches_size_other) X(sum_batch_us_size_other) \
    X(disk_sector_bucket) X(n_disk_sector_bucket_samples)

struct QueryTiming {
    uint64_t start=0,end=0,wait=0,merge_pages=0;
    int worker=0;
};
struct SavedStats {
    QueryTiming timing;
#define DECLARE(name) decltype(QueryStats::name) name{};
    MERIT_STAT_FIELDS(DECLARE)
#undef DECLARE
    void save(const QueryStats& row){
#define SAVE(name) name=row.name;
        MERIT_STAT_FIELDS(SAVE)
#undef SAVE
    }
    void restore(QueryStats& row) const {
#define RESTORE(name) row.name=name;
        MERIT_STAT_FIELDS(RESTORE)
#undef RESTORE
    }
};
#undef MERIT_STAT_FIELDS
static_assert(std::is_trivially_copyable_v<SavedStats>);

class WindowedQueryStats {
    static constexpr size_t capacity=32768;
    struct Block { long offset; size_t bytes; };
    const size_t count;
    const bool detailed;
    struct CloseFile { void operator()(FILE* f) const { std::fclose(f); } };
    std::unique_ptr<FILE,CloseFile> file;
    std::vector<Block> blocks;
    std::vector<QueryStats> rows;
    std::vector<QueryTiming> timing;
    std::vector<SavedStats> saved;
    std::vector<char> encoded;
    size_t loaded=SIZE_MAX;

    void read_window(size_t window){
        if(detailed || loaded==window)return;
        const auto& block=blocks.at(window);
        if (std::fseek(file.get(),block.offset,SEEK_SET)!=0 ||
            std::fread(encoded.data(),1,block.bytes,file.get())!=block.bytes)
            throw std::runtime_error("cannot read query statistics");
        size_t n=std::min(capacity,count-window*capacity);
        size_t bytes=n*sizeof(SavedStats);
        if(ZSTD_decompress(saved.data(),bytes,encoded.data(),block.bytes)!=bytes)
            throw std::runtime_error("invalid query statistics block");
        for(size_t i=0;i<n;++i){
            saved[i].restore(rows[i]);
            timing[i]=saved[i].timing;
        }
        loaded=window;
    }
public:
    WindowedQueryStats(size_t total,bool detailed_paths)
        :count(total),detailed(detailed_paths),rows(detailed?count:std::min(capacity,count)),timing(rows.size()){
        if(!detailed){
            file.reset(std::tmpfile());
            if(!file)throw std::runtime_error("cannot open temporary query statistics file");
            saved.resize(rows.size());
            encoded.resize(ZSTD_compressBound(saved.size()*sizeof(SavedStats)));
        }
    }
    size_t window_size() const {return capacity;}
    QueryStats& active(size_t i){return rows[detailed?i:i%capacity];}
    QueryTiming& times(size_t i){return timing[detailed?i:i%capacity];}
    void seal(size_t start,size_t end){
        if(detailed)return;
        for(size_t i=0;i<end-start;++i){
            saved[i].save(rows[i]);
            saved[i].timing=timing[i];
            rows[i]=QueryStats{};
        }
        size_t bytes=ZSTD_compress(encoded.data(),encoded.size(),saved.data(),(end-start)*sizeof(SavedStats),1);
        const auto offset=std::ftell(file.get());
        if(offset<0 || ZSTD_isError(bytes) || std::fwrite(encoded.data(),1,bytes,file.get())!=bytes)
            throw std::runtime_error("cannot archive query statistics");
        blocks.push_back({offset,bytes});
    }
    const QueryStats& operator[](size_t i){read_window(i/capacity);return active(i);}
    template<class T,class F> double mean(size_t n,F field){
        double sum=0;
        for(size_t i=0;i<n;++i)sum+=static_cast<T>(field((*this)[i]));
        return sum/n;
    }
    template<class T,class F> T percentile(size_t n,float fraction,F field){
        std::vector<T> values(n);
        for(size_t i=0;i<n;++i)values[i]=field((*this)[i]);
        auto at=values.begin()+static_cast<size_t>(fraction*n);
        std::nth_element(values.begin(),at,values.end());
        return *at;
    }
    long archived_bytes() const {return blocks.empty()?0:blocks.back().offset+blocks.back().bytes;}
};
}
