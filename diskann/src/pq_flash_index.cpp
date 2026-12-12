// Copyright (c) Microsoft Corporation. All rights reserved.
// Licensed under the MIT license.

#include "common_includes.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <numeric>
#include <optional>
#include <shared_mutex>
#include <sstream>
#include <thread>

#include "index.h"
#include "timer.h"
#include "pq.h"
#include "pq_scratch.h"
#include "pq_flash_index.h"
#include "cosine_similarity.h"
#include "split_vector_query.h"
#include "defaults.h"
#include "neighborcache_lock_metrics.h"

#ifdef _WINDOWS
#include "windows_aligned_file_reader.h"
#else
#include "linux_aligned_file_reader.h"
#include <pthread.h>
#include <sched.h>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace
{
inline void record_disk_read_batch_stats(diskann::QueryStats *stats, float batch_us,
                                         const std::vector<uint64_t> &miss_sector_ids, uint64_t max_graph_sector)
{
#if NEIGHBORCACHE_ENABLE_PROFILING
    const size_t bs = miss_sector_ids.size();
    stats->n_disk_read_batches++;
    stats->sum_batch_io_us += batch_us;
    if (bs == 1)
    {
        stats->n_batches_size1++;
        stats->sum_batch_us_size1 += batch_us;
    }
    else if (bs == 2)
    {
        stats->n_batches_size2++;
        stats->sum_batch_us_size2 += batch_us;
    }
    else
    {
        stats->n_batches_size_other++;
        stats->sum_batch_us_size_other += batch_us;
    }
    for (uint64_t sid : miss_sector_ids)
    {
        unsigned b = 0;
        if (max_graph_sector > 0)
        {
            b = (unsigned)((sid * diskann::QueryStats::DISK_SECTOR_BUCKETS) / max_graph_sector);
            if (b >= diskann::QueryStats::DISK_SECTOR_BUCKETS)
                b = (unsigned)(diskann::QueryStats::DISK_SECTOR_BUCKETS - 1);
        }
        stats->disk_sector_bucket[b]++;
    }
    stats->n_disk_sector_bucket_samples += (unsigned)miss_sector_ids.size();
#else
    (void)stats;
    (void)batch_us;
    (void)miss_sector_ids;
    (void)max_graph_sector;
#endif
}
} // namespace

// sector # beyond the end of graph where data for id is present for reordering
#define VECTOR_SECTOR_NO(id) (static_cast<uint64_t>(id) / _nvecs_per_sector + _reorder_data_start_sector)
#define VECTOR_SECTOR_OFFSET(id) ((((uint64_t)(id)) % _nvecs_per_sector) * _data_dim * sizeof(float))

namespace diskann
{

template <typename T, typename LabelT>
PQFlashIndex<T, LabelT>::PQFlashIndex(std::shared_ptr<AlignedFileReader> &fileReader, diskann::Metric m)
    : reader(fileReader), metric(m), _thread_data(nullptr)
{
    diskann::Metric metric_to_invoke = m;
    if (m == diskann::Metric::COSINE || m == diskann::Metric::INNER_PRODUCT)
    {
        if (std::is_floating_point<T>::value)
        {
            diskann::cout << "Since data is floating point, we assume that it has been appropriately pre-processed "
                             "(normalization for cosine, and convert-to-l2 by adding extra dimension for MIPS). So we "
                             "shall invoke an l2 distance function."
                          << std::endl;
            metric_to_invoke = diskann::Metric::L2;
        }
        else
        {
            diskann::cerr << "WARNING: Cannot normalize integral data types."
                          << " This may result in erroneous results or poor recall."
                          << " Consider using L2 distance with integral data types." << std::endl;
        }
    }

    this->_dist_cmp.reset(diskann::get_distance_function<T>(metric_to_invoke));
    this->_dist_cmp_float.reset(diskann::get_distance_function<float>(metric_to_invoke));
}

#ifndef EXEC_ENV_OLS
template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::load_mem_index(const std::string &prefix, uint32_t num_threads, uint32_t mem_l)
{
    if (prefix.empty() || !num_threads || !mem_l || !_load_flag)
        throw std::invalid_argument("Navigation requires a loaded disk index, a graph prefix, threads and positive mem_L");

    // The navigation graph uses original vectors. The on-disk MIPS transform adds one dimension.
    const auto dim = _data_dim - (metric == Metric::INNER_PRODUCT);
    size_t rows = 0, cols = 0;
    const size_t header_bytes = 2 * sizeof(uint32_t);
    const auto data_bytes = get_file_size(prefix + ".data");
    if (data_bytes < header_bytes)
        throw std::invalid_argument("Missing or truncated navigation vectors: " + prefix + ".data");
    get_bin_metadata(prefix + ".data", rows, cols);
    if (!rows || rows > _num_points || cols != dim ||
        data_bytes - header_bytes != rows * uint64_t(dim) * sizeof(T))
        throw std::invalid_argument("Navigation vectors do not match disk index dimensions or data type");
    size_t tag_rows = 0, tag_cols = 0;
    if (get_file_size(prefix + ".tags") != header_bytes + rows * sizeof(uint32_t))
        throw std::invalid_argument("Expected one uint32 disk node ID per navigation vector: " + prefix + ".tags");
    get_bin_metadata(prefix + ".tags", tag_rows, tag_cols);
    if (tag_rows != rows || tag_cols != 1)
        throw std::invalid_argument("Invalid navigation tag file dimensions");
    if (get_graph_num_frozen_points(prefix) != 0)
        throw std::invalid_argument("Navigation requires a static memory graph");
    auto graph = std::make_unique<Index<T, uint32_t, uint32_t>>(metric, dim, 0, nullptr, nullptr, 0, false, true);
    mem_l = static_cast<uint32_t>(std::min<size_t>(mem_l, rows));
    graph->load(prefix.c_str(), num_threads, mem_l);
    tsl::robin_set<uint32_t> tags;
    graph->get_active_tags(tags);
    if (tags.size() != rows || std::any_of(tags.begin(), tags.end(), [&](uint32_t id) { return id >= _num_points; }))
        throw std::invalid_argument("Navigation tags must be unique disk index node IDs in range");
    _mem_index = std::move(graph);
    _mem_l = mem_l;
}
#endif

template <typename T, typename LabelT> PQFlashIndex<T, LabelT>::~PQFlashIndex()
{
#ifndef EXEC_ENV_OLS
    if (data != nullptr)
    {
        delete[] data;
    }
#endif

    if (_centroid_data != nullptr)
        aligned_free(_centroid_data);
    // delete backing bufs for nhood and coord cache
    if (_nhood_cache_buf != nullptr)
    {
        delete[] _nhood_cache_buf;
        diskann::aligned_free(_coord_cache_buf);
    }

    if (_load_flag)
    {
        diskann::cout << "Clearing scratch" << std::endl;
        ScratchStoreManager<SSDThreadData<T>> manager(this->_thread_data);
        manager.destroy();
        this->reader->deregister_all_threads();
        reader->close();
    }
    if (_pts_to_label_offsets != nullptr)
    {
        delete[] _pts_to_label_offsets;
    }
    if (_pts_to_label_counts != nullptr)
    {
        delete[] _pts_to_label_counts;
    }
    if (_pts_to_labels != nullptr)
    {
        delete[] _pts_to_labels;
    }
    if (_medoids != nullptr)
    {
        delete[] _medoids;
    }
}

template <typename T, typename LabelT> inline uint64_t PQFlashIndex<T, LabelT>::get_node_sector(uint64_t node_id)
{
    return 1 + (_nnodes_per_sector > 0 ? node_id / _nnodes_per_sector
                                       : node_id * DIV_ROUND_UP(_max_node_len, defaults::SECTOR_LEN));
}

template <typename T, typename LabelT>
inline char *PQFlashIndex<T, LabelT>::offset_to_node(char *sector_buf, uint64_t node_id)
{
    return sector_buf + (_nnodes_per_sector == 0 ? 0 : (node_id % _nnodes_per_sector) * _max_node_len);
}

template <typename T, typename LabelT> inline uint32_t *PQFlashIndex<T, LabelT>::offset_to_node_nhood(char *node_buf)
{
    return (unsigned *)(node_buf + _disk_bytes_per_point);
}

template <typename T, typename LabelT> inline T *PQFlashIndex<T, LabelT>::offset_to_node_coords(char *node_buf)
{
    return (T *)(node_buf);
}

template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::setup_thread_data(uint64_t nthreads, uint64_t visited_reserve)
{
    diskann::cout << "Setting up thread-specific contexts for nthreads: " << nthreads << std::endl;
// omp parallel for to generate unique thread IDs
#pragma omp parallel for num_threads((int)nthreads)
    for (int64_t thread = 0; thread < (int64_t)nthreads; thread++)
    {
#pragma omp critical
        {
            SSDThreadData<T> *data = new SSDThreadData<T>(this->_aligned_dim, visited_reserve);
            this->reader->register_thread();
            data->ctx = this->reader->get_ctx();
            this->_thread_data.push(data);
        }
    }
    _load_flag = true;
}

template <typename T, typename LabelT>
std::vector<bool> PQFlashIndex<T, LabelT>::read_nodes(const std::vector<uint32_t> &node_ids,
                                                      std::vector<T *> &coord_buffers,
                                                      std::vector<std::pair<uint32_t, uint32_t *>> &nbr_buffers)
{
    std::vector<AlignedRead> read_reqs;
    std::vector<bool> retval(node_ids.size(), true);

    char *buf = nullptr;
    auto num_sectors = _nnodes_per_sector > 0 ? 1 : DIV_ROUND_UP(_max_node_len, defaults::SECTOR_LEN);
    alloc_aligned((void **)&buf, node_ids.size() * num_sectors * defaults::SECTOR_LEN, defaults::SECTOR_LEN);

    // create read requests
    for (size_t i = 0; i < node_ids.size(); ++i)
    {
        auto node_id = node_ids[i];

        AlignedRead read;
        read.len = num_sectors * defaults::SECTOR_LEN;
        read.buf = buf + i * num_sectors * defaults::SECTOR_LEN;
        read.offset = get_node_sector(node_id) * defaults::SECTOR_LEN;
        read_reqs.push_back(read);
    }

    // borrow thread data and issue reads
    ScratchStoreManager<SSDThreadData<T>> manager(this->_thread_data);
    auto this_thread_data = manager.scratch_space();
    IOContext &ctx = this_thread_data->ctx;
    reader->read(read_reqs, ctx);

    // copy reads into buffers
    for (uint32_t i = 0; i < read_reqs.size(); i++)
    {
#if defined(_WINDOWS) && defined(USE_BING_INFRA) // this block is to handle failed reads in
                                                 // production settings
        if ((*ctx.m_pRequestsStatus)[i] != IOContext::READ_SUCCESS)
        {
            retval[i] = false;
            continue;
        }
#endif

        char *node_buf = offset_to_node((char *)read_reqs[i].buf, node_ids[i]);

        if (coord_buffers[i] != nullptr)
        {
            T *node_coords = offset_to_node_coords(node_buf);
            memcpy(coord_buffers[i], node_coords, _disk_bytes_per_point);
        }

        if (nbr_buffers[i].second != nullptr)
        {
            uint32_t *node_nhood = offset_to_node_nhood(node_buf);
            auto num_nbrs = *node_nhood;
            nbr_buffers[i].first = num_nbrs;
            memcpy(nbr_buffers[i].second, node_nhood + 1, num_nbrs * sizeof(uint32_t));
        }
    }

    aligned_free(buf);

    return retval;
}

template <typename T, typename LabelT> void PQFlashIndex<T, LabelT>::load_cache_list(std::vector<uint32_t> &node_list)
{
    diskann::cout << "Loading the cache list into memory.." << std::flush;
    size_t num_cached_nodes = node_list.size();

    // Allocate space for neighborhood cache
    _nhood_cache_buf = new uint32_t[num_cached_nodes * (_max_degree + 1)];
    memset(_nhood_cache_buf, 0, num_cached_nodes * (_max_degree + 1));

    // Allocate space for coordinate cache
    size_t coord_cache_buf_len = num_cached_nodes * _aligned_dim;
    diskann::alloc_aligned((void **)&_coord_cache_buf, coord_cache_buf_len * sizeof(T), 8 * sizeof(T));
    memset(_coord_cache_buf, 0, coord_cache_buf_len * sizeof(T));

    size_t BLOCK_SIZE = 8;
    size_t num_blocks = DIV_ROUND_UP(num_cached_nodes, BLOCK_SIZE);
    for (size_t block = 0; block < num_blocks; block++)
    {
        size_t start_idx = block * BLOCK_SIZE;
        size_t end_idx = (std::min)(num_cached_nodes, (block + 1) * BLOCK_SIZE);

        // Copy offset into buffers to read into
        std::vector<uint32_t> nodes_to_read;
        std::vector<T *> coord_buffers;
        std::vector<std::pair<uint32_t, uint32_t *>> nbr_buffers;
        for (size_t node_idx = start_idx; node_idx < end_idx; node_idx++)
        {
            nodes_to_read.push_back(node_list[node_idx]);
            coord_buffers.push_back(_coord_cache_buf + node_idx * _aligned_dim);
            nbr_buffers.emplace_back(0, _nhood_cache_buf + node_idx * (_max_degree + 1));
        }

        // issue the reads
        auto read_status = read_nodes(nodes_to_read, coord_buffers, nbr_buffers);

        // check for success and insert into the cache.
        for (size_t i = 0; i < read_status.size(); i++)
        {
            if (read_status[i] == true)
            {
                _coord_cache.insert(std::make_pair(nodes_to_read[i], coord_buffers[i]));
                _nhood_cache.insert(std::make_pair(nodes_to_read[i], nbr_buffers[i]));
            }
        }
    }
    diskann::cout << "..done." << std::endl;
}

#ifdef EXEC_ENV_OLS
template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::generate_cache_list_from_sample_queries(MemoryMappedFiles &files, std::string sample_bin,
                                                                      uint64_t l_search, uint64_t beamwidth,
                                                                      uint64_t num_nodes_to_cache, uint32_t nthreads,
                                                                      std::vector<uint32_t> &node_list)
{
#else
template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::generate_cache_list_from_sample_queries(std::string sample_bin, uint64_t l_search,
                                                                      uint64_t beamwidth, uint64_t num_nodes_to_cache,
                                                                      uint32_t nthreads,
                                                                      std::vector<uint32_t> &node_list)
{
#endif
    if (num_nodes_to_cache >= this->_num_points)
    {
        // for small num_points and big num_nodes_to_cache, use below way to get the node_list quickly
        node_list.resize(this->_num_points);
        for (uint32_t i = 0; i < this->_num_points; ++i)
        {
            node_list[i] = i;
        }
        return;
    }

    this->_count_visited_nodes = true;
    this->_node_visit_counter.clear();
    this->_node_visit_counter.resize(this->_num_points);
    for (uint32_t i = 0; i < _node_visit_counter.size(); i++)
    {
        this->_node_visit_counter[i].first = i;
        this->_node_visit_counter[i].second = 0;
    }

    uint64_t sample_num, sample_dim, sample_aligned_dim;
    T *samples;

#ifdef EXEC_ENV_OLS
    if (files.fileExists(sample_bin))
    {
        diskann::load_aligned_bin<T>(files, sample_bin, samples, sample_num, sample_dim, sample_aligned_dim);
    }
#else
    if (file_exists(sample_bin))
    {
        diskann::load_aligned_bin<T>(sample_bin, samples, sample_num, sample_dim, sample_aligned_dim);
    }
#endif
    else
    {
        diskann::cerr << "Sample bin file not found. Not generating cache." << std::endl;
        return;
    }

    std::vector<uint64_t> tmp_result_ids_64(sample_num, 0);
    std::vector<float> tmp_result_dists(sample_num, 0);

    bool filtered_search = false;
    std::vector<LabelT> random_query_filters(sample_num);
    if (_filter_to_medoid_ids.size() != 0)
    {
        filtered_search = true;
        generate_random_labels(random_query_filters, (uint32_t)sample_num, nthreads);
    }

#pragma omp parallel for schedule(dynamic, 1) num_threads(nthreads)
    for (int64_t i = 0; i < (int64_t)sample_num; i++)
    {
        auto &label_for_search = random_query_filters[i];
        // run a search on the sample query with a random label (sampled from base label distribution), and it will
        // concurrently update the node_visit_counter to track most visited nodes. The last false is to not use the
        // "use_reorder_data" option which enables a final reranking if the disk index itself contains only PQ data.
        cached_beam_search(samples + (i * sample_aligned_dim), 1, l_search, tmp_result_ids_64.data() + i,
                           tmp_result_dists.data() + i, beamwidth, filtered_search, label_for_search, false);
    }

    std::sort(this->_node_visit_counter.begin(), _node_visit_counter.end(),
              [](std::pair<uint32_t, uint32_t> &left, std::pair<uint32_t, uint32_t> &right) {
                  return left.second > right.second;
              });
    node_list.clear();
    node_list.shrink_to_fit();
    num_nodes_to_cache = std::min(num_nodes_to_cache, this->_node_visit_counter.size());
    node_list.reserve(num_nodes_to_cache);
    for (uint64_t i = 0; i < num_nodes_to_cache; i++)
    {
        node_list.push_back(this->_node_visit_counter[i].first);
    }
    this->_count_visited_nodes = false;

    diskann::aligned_free(samples);
}

template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::cache_bfs_levels(uint64_t num_nodes_to_cache, std::vector<uint32_t> &node_list,
                                               const bool shuffle, double max_fraction)
{
    std::random_device rng;
    std::mt19937 urng(rng());

    tsl::robin_set<uint32_t> node_set;

    max_fraction = std::max(0.0, std::min(1.0, max_fraction));
    const uint64_t max_nodes = (uint64_t)(std::round(this->_num_points * max_fraction));
    if (num_nodes_to_cache > max_nodes)
    {
        diskann::cout << "Reducing nodes to cache from: " << num_nodes_to_cache << " to: " << max_nodes << " ("
                      << (max_fraction * 100.0) << " percent of total nodes:" << this->_num_points << ")"
                      << std::endl;
        num_nodes_to_cache = max_nodes == 0 ? 1 : max_nodes;
    }
    diskann::cout << "Caching " << num_nodes_to_cache << "..." << std::endl;

    std::unique_ptr<tsl::robin_set<uint32_t>> cur_level, prev_level;
    cur_level = std::make_unique<tsl::robin_set<uint32_t>>();
    prev_level = std::make_unique<tsl::robin_set<uint32_t>>();

    for (uint64_t miter = 0; miter < _num_medoids && cur_level->size() < num_nodes_to_cache; miter++)
    {
        cur_level->insert(_medoids[miter]);
    }

    if ((_filter_to_medoid_ids.size() > 0) && (cur_level->size() < num_nodes_to_cache))
    {
        for (auto &x : _filter_to_medoid_ids)
        {
            for (auto &y : x.second)
            {
                cur_level->insert(y);
                if (cur_level->size() == num_nodes_to_cache)
                    break;
            }
            if (cur_level->size() == num_nodes_to_cache)
                break;
        }
    }

    uint64_t lvl = 1;
    uint64_t prev_node_set_size = 0;
    while ((node_set.size() + cur_level->size() < num_nodes_to_cache) && cur_level->size() != 0)
    {
        // swap prev_level and cur_level
        std::swap(prev_level, cur_level);
        // clear cur_level
        cur_level->clear();

        std::vector<uint32_t> nodes_to_expand;

        for (const uint32_t &id : *prev_level)
        {
            if (node_set.find(id) != node_set.end())
            {
                continue;
            }
            node_set.insert(id);
            nodes_to_expand.push_back(id);
        }

        if (shuffle)
            std::shuffle(nodes_to_expand.begin(), nodes_to_expand.end(), urng);
        else
            std::sort(nodes_to_expand.begin(), nodes_to_expand.end());

        diskann::cout << "Level: " << lvl << std::flush;
        bool finish_flag = false;

        uint64_t BLOCK_SIZE = 1024;
        uint64_t nblocks = DIV_ROUND_UP(nodes_to_expand.size(), BLOCK_SIZE);
        for (size_t block = 0; block < nblocks && !finish_flag; block++)
        {
            diskann::cout << "." << std::flush;
            size_t start = block * BLOCK_SIZE;
            size_t end = (std::min)((block + 1) * BLOCK_SIZE, nodes_to_expand.size());

            std::vector<uint32_t> nodes_to_read;
            std::vector<T *> coord_buffers(end - start, nullptr);
            std::vector<std::pair<uint32_t, uint32_t *>> nbr_buffers;

            for (size_t cur_pt = start; cur_pt < end; cur_pt++)
            {
                nodes_to_read.push_back(nodes_to_expand[cur_pt]);
                nbr_buffers.emplace_back(0, new uint32_t[_max_degree + 1]);
            }

            // issue read requests
            auto read_status = read_nodes(nodes_to_read, coord_buffers, nbr_buffers);

            // process each nhood buf
            for (uint32_t i = 0; i < read_status.size(); i++)
            {
                if (read_status[i] == false)
                {
                    continue;
                }
                else
                {
                    uint32_t nnbrs = nbr_buffers[i].first;
                    uint32_t *nbrs = nbr_buffers[i].second;

                    // explore next level
                    for (uint32_t j = 0; j < nnbrs && !finish_flag; j++)
                    {
                        if (node_set.find(nbrs[j]) == node_set.end())
                        {
                            cur_level->insert(nbrs[j]);
                        }
                        if (cur_level->size() + node_set.size() >= num_nodes_to_cache)
                        {
                            finish_flag = true;
                        }
                    }
                }
                delete[] nbr_buffers[i].second;
            }
        }

        diskann::cout << ". #nodes: " << node_set.size() - prev_node_set_size
                      << ", #nodes thus far: " << node_set.size() << std::endl;
        prev_node_set_size = node_set.size();
        lvl++;
    }

    assert(node_set.size() + cur_level->size() == num_nodes_to_cache || cur_level->size() == 0);

    node_list.clear();
    node_list.reserve(node_set.size() + cur_level->size());
    for (auto node : node_set)
        node_list.push_back(node);
    for (auto node : *cur_level)
        node_list.push_back(node);

    diskann::cout << "Level: " << lvl << std::flush;
    diskann::cout << ". #nodes: " << node_list.size() - prev_node_set_size << ", #nodes thus far: " << node_list.size()
                  << std::endl;
    diskann::cout << "done" << std::endl;
}

template <typename T, typename LabelT> void PQFlashIndex<T, LabelT>::use_medoids_data_as_centroids()
{
    if (_centroid_data != nullptr)
        aligned_free(_centroid_data);
    alloc_aligned(((void **)&_centroid_data), _num_medoids * _aligned_dim * sizeof(float), 32);
    std::memset(_centroid_data, 0, _num_medoids * _aligned_dim * sizeof(float));

    diskann::cout << "Loading centroid data from medoids vector data of " << _num_medoids << " medoid(s)" << std::endl;

    std::vector<uint32_t> nodes_to_read;
    std::vector<T *> medoid_bufs;
    std::vector<std::pair<uint32_t, uint32_t *>> nbr_bufs;

    for (uint64_t cur_m = 0; cur_m < _num_medoids; cur_m++)
    {
        nodes_to_read.push_back(_medoids[cur_m]);
        medoid_bufs.push_back(new T[_data_dim]);
        nbr_bufs.emplace_back(0, nullptr);
    }

    auto read_status = read_nodes(nodes_to_read, medoid_bufs, nbr_bufs);

    for (uint64_t cur_m = 0; cur_m < _num_medoids; cur_m++)
    {
        if (read_status[cur_m] == true)
        {
            if (!_use_disk_index_pq)
            {
                for (uint32_t i = 0; i < _data_dim; i++)
                    _centroid_data[cur_m * _aligned_dim + i] = medoid_bufs[cur_m][i];
            }
            else
            {
                _disk_pq_table.inflate_vector((uint8_t *)medoid_bufs[cur_m], (_centroid_data + cur_m * _aligned_dim));
            }
        }
        else
        {
            throw ANNException("Unable to read a medoid", -1, __FUNCSIG__, __FILE__, __LINE__);
        }
        delete[] medoid_bufs[cur_m];
    }
}

template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::generate_random_labels(std::vector<LabelT> &labels, const uint32_t num_labels,
                                                     const uint32_t nthreads)
{
    std::random_device rd;
    labels.clear();
    labels.resize(num_labels);

    uint64_t num_total_labels = _pts_to_label_offsets[_num_points - 1] + _pts_to_label_counts[_num_points - 1];
    std::mt19937 gen(rd());
    if (num_total_labels == 0)
    {
        std::stringstream stream;
        stream << "No labels found in data. Not sampling random labels ";
        diskann::cerr << stream.str() << std::endl;
        throw diskann::ANNException(stream.str(), -1, __FUNCSIG__, __FILE__, __LINE__);
    }
    std::uniform_int_distribution<uint64_t> dis(0, num_total_labels - 1);

#pragma omp parallel for schedule(dynamic, 1) num_threads(nthreads)
    for (int64_t i = 0; i < num_labels; i++)
    {
        uint64_t rnd_loc = dis(gen);
        labels[i] = (LabelT)_pts_to_labels[rnd_loc];
    }
}

template <typename T, typename LabelT>
std::unordered_map<std::string, LabelT> PQFlashIndex<T, LabelT>::load_label_map(std::basic_istream<char> &map_reader)
{
    std::unordered_map<std::string, LabelT> string_to_int_mp;
    std::string line, token;
    LabelT token_as_num;
    std::string label_str;
    while (std::getline(map_reader, line))
    {
        std::istringstream iss(line);
        getline(iss, token, '\t');
        label_str = token;
        getline(iss, token, '\t');
        token_as_num = (LabelT)std::stoul(token);
        string_to_int_mp[label_str] = token_as_num;
    }
    return string_to_int_mp;
}

template <typename T, typename LabelT>
LabelT PQFlashIndex<T, LabelT>::get_converted_label(const std::string &filter_label)
{
    if (_label_map.find(filter_label) != _label_map.end())
    {
        return _label_map[filter_label];
    }
    if (_use_universal_label)
    {
        return _universal_filter_label;
    }
    std::stringstream stream;
    stream << "Unable to find label in the Label Map";
    diskann::cerr << stream.str() << std::endl;
    throw diskann::ANNException(stream.str(), -1, __FUNCSIG__, __FILE__, __LINE__);
}

template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::reset_stream_for_reading(std::basic_istream<char> &infile)
{
    infile.clear();
    infile.seekg(0);
}

template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::get_label_file_metadata(const std::string &fileContent, uint32_t &num_pts,
                                                      uint32_t &num_total_labels)
{
    num_pts = 0;
    num_total_labels = 0;

    size_t file_size = fileContent.length();

    std::string label_str;
    size_t cur_pos = 0;
    size_t next_pos = 0;
    while (cur_pos < file_size && cur_pos != std::string::npos)
    {
        next_pos = fileContent.find('\n', cur_pos);
        if (next_pos == std::string::npos)
        {
            break;
        }

        size_t lbl_pos = cur_pos;
        size_t next_lbl_pos = 0;
        while (lbl_pos < next_pos && lbl_pos != std::string::npos)
        {
            next_lbl_pos = fileContent.find(',', lbl_pos);
            if (next_lbl_pos == std::string::npos) // the last label
            {
                next_lbl_pos = next_pos;
            }

            num_total_labels++;

            lbl_pos = next_lbl_pos + 1;
        }

        cur_pos = next_pos + 1;

        num_pts++;
    }

    diskann::cout << "Labels file metadata: num_points: " << num_pts << ", #total_labels: " << num_total_labels
                  << std::endl;
}

template <typename T, typename LabelT>
inline bool PQFlashIndex<T, LabelT>::point_has_label(uint32_t point_id, LabelT label_id)
{
    uint32_t start_vec = _pts_to_label_offsets[point_id];
    uint32_t num_lbls = _pts_to_label_counts[point_id];
    bool ret_val = false;
    for (uint32_t i = 0; i < num_lbls; i++)
    {
        if (_pts_to_labels[start_vec + i] == label_id)
        {
            ret_val = true;
            break;
        }
    }
    return ret_val;
}

template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::parse_label_file(std::basic_istream<char> &infile, size_t &num_points_labels)
{
    infile.seekg(0, std::ios::end);
    size_t file_size = infile.tellg();

    std::string buffer(file_size, ' ');

    infile.seekg(0, std::ios::beg);
    infile.read(&buffer[0], file_size);

    std::string line;
    uint32_t line_cnt = 0;

    uint32_t num_pts_in_label_file;
    uint32_t num_total_labels;
    get_label_file_metadata(buffer, num_pts_in_label_file, num_total_labels);

    _pts_to_label_offsets = new uint32_t[num_pts_in_label_file];
    _pts_to_label_counts = new uint32_t[num_pts_in_label_file];
    _pts_to_labels = new LabelT[num_total_labels];
    uint32_t labels_seen_so_far = 0;

    std::string label_str;
    size_t cur_pos = 0;
    size_t next_pos = 0;
    while (cur_pos < file_size && cur_pos != std::string::npos)
    {
        next_pos = buffer.find('\n', cur_pos);
        if (next_pos == std::string::npos)
        {
            break;
        }

        _pts_to_label_offsets[line_cnt] = labels_seen_so_far;
        uint32_t &num_lbls_in_cur_pt = _pts_to_label_counts[line_cnt];
        num_lbls_in_cur_pt = 0;

        size_t lbl_pos = cur_pos;
        size_t next_lbl_pos = 0;
        while (lbl_pos < next_pos && lbl_pos != std::string::npos)
        {
            next_lbl_pos = buffer.find(',', lbl_pos);
            if (next_lbl_pos == std::string::npos) // the last label in the whole file
            {
                next_lbl_pos = next_pos;
            }

            if (next_lbl_pos > next_pos) // the last label in one line, just read to the end
            {
                next_lbl_pos = next_pos;
            }

            label_str.assign(buffer.c_str() + lbl_pos, next_lbl_pos - lbl_pos);
            if (label_str[label_str.length() - 1] == '\t') // '\t' won't exist in label file?
            {
                label_str.erase(label_str.length() - 1);
            }

            LabelT token_as_num = (LabelT)std::stoul(label_str);
            _pts_to_labels[labels_seen_so_far++] = (LabelT)token_as_num;
            num_lbls_in_cur_pt++;

            // move to next label
            lbl_pos = next_lbl_pos + 1;
        }

        // move to next line
        cur_pos = next_pos + 1;

        if (num_lbls_in_cur_pt == 0)
        {
            diskann::cout << "No label found for point " << line_cnt << std::endl;
            exit(-1);
        }

        line_cnt++;
    }

    num_points_labels = line_cnt;
    reset_stream_for_reading(infile);
}

template <typename T, typename LabelT> void PQFlashIndex<T, LabelT>::set_universal_label(const LabelT &label)
{
    _use_universal_label = true;
    _universal_filter_label = label;
}

#ifdef EXEC_ENV_OLS
template <typename T, typename LabelT>
int PQFlashIndex<T, LabelT>::load(MemoryMappedFiles &files, uint32_t num_threads, const char *index_prefix)
{
#else
template <typename T, typename LabelT> int PQFlashIndex<T, LabelT>::load(uint32_t num_threads, const char *index_prefix)
{
#endif
    std::string pq_table_bin = std::string(index_prefix) + "_pq_pivots.bin";
    std::string pq_compressed_vectors = std::string(index_prefix) + "_pq_compressed.bin";
    std::string _disk_index_file = std::string(index_prefix) + "_disk.index";
#ifdef EXEC_ENV_OLS
    return load_from_separate_paths(files, num_threads, _disk_index_file.c_str(), pq_table_bin.c_str(),
                                    pq_compressed_vectors.c_str());
#else
    return load_from_separate_paths(num_threads, _disk_index_file.c_str(), pq_table_bin.c_str(),
                                    pq_compressed_vectors.c_str());
#endif
}

#ifdef EXEC_ENV_OLS
template <typename T, typename LabelT>
int PQFlashIndex<T, LabelT>::load_from_separate_paths(diskann::MemoryMappedFiles &files, uint32_t num_threads,
                                                      const char *index_filepath, const char *pivots_filepath,
                                                      const char *compressed_filepath)
{
#else
template <typename T, typename LabelT>
int PQFlashIndex<T, LabelT>::load_from_separate_paths(uint32_t num_threads, const char *index_filepath,
                                                      const char *pivots_filepath, const char *compressed_filepath)
{
#endif
    std::string pq_table_bin = pivots_filepath;
    std::string pq_compressed_vectors = compressed_filepath;
    std::string _disk_index_file = index_filepath;
    std::string medoids_file = std::string(_disk_index_file) + "_medoids.bin";
    std::string centroids_file = std::string(_disk_index_file) + "_centroids.bin";

    std::string labels_file = std ::string(_disk_index_file) + "_labels.txt";
    std::string labels_to_medoids = std ::string(_disk_index_file) + "_labels_to_medoids.txt";
    std::string dummy_map_file = std ::string(_disk_index_file) + "_dummy_map.txt";
    std::string labels_map_file = std ::string(_disk_index_file) + "_labels_map.txt";
    size_t num_pts_in_label_file = 0;

    size_t pq_file_dim, pq_file_num_centroids;
#ifdef EXEC_ENV_OLS
    get_bin_metadata(files, pq_table_bin, pq_file_num_centroids, pq_file_dim, METADATA_SIZE);
#else
    get_bin_metadata(pq_table_bin, pq_file_num_centroids, pq_file_dim, METADATA_SIZE);
#endif

    this->_disk_index_file = _disk_index_file;
    _base_disk_index_bytes = get_file_size(_disk_index_file);

    if (pq_file_num_centroids != 256)
    {
        diskann::cout << "Error. Number of PQ centroids is not 256. Exiting." << std::endl;
        return -1;
    }

    this->_data_dim = pq_file_dim;
    // will change later if we use PQ on disk or if we are using
    // inner product without PQ
    this->_disk_bytes_per_point = this->_data_dim * sizeof(T);
    this->_aligned_dim = ROUND_UP(pq_file_dim, 8);

    size_t npts_u64, nchunks_u64;
#ifdef EXEC_ENV_OLS
    diskann::load_bin<uint8_t>(files, pq_compressed_vectors, this->data, npts_u64, nchunks_u64);
#else
    diskann::load_bin<uint8_t>(pq_compressed_vectors, this->data, npts_u64, nchunks_u64);
#endif

    this->_num_points = npts_u64;
    this->_n_chunks = nchunks_u64;
    this->_hotness_profiler.init(npts_u64);
#ifdef EXEC_ENV_OLS
    if (files.fileExists(labels_file))
    {
        FileContent &content_labels = files.getContent(labels_file);
        std::stringstream infile(std::string((const char *)content_labels._content, content_labels._size));
#else
    if (file_exists(labels_file))
    {
        std::ifstream infile(labels_file, std::ios::binary);
        if (infile.fail())
        {
            throw diskann::ANNException(std::string("Failed to open file ") + labels_file, -1);
        }
#endif
        parse_label_file(infile, num_pts_in_label_file);
        assert(num_pts_in_label_file == this->_num_points);

#ifndef EXEC_ENV_OLS
        infile.close();
#endif

#ifdef EXEC_ENV_OLS
        FileContent &content_labels_map = files.getContent(labels_map_file);
        std::stringstream map_reader(std::string((const char *)content_labels_map._content, content_labels_map._size));
#else
        std::ifstream map_reader(labels_map_file);
#endif
        _label_map = load_label_map(map_reader);

#ifndef EXEC_ENV_OLS
        map_reader.close();
#endif

#ifdef EXEC_ENV_OLS
        if (files.fileExists(labels_to_medoids))
        {
            FileContent &content_labels_to_meoids = files.getContent(labels_to_medoids);
            std::stringstream medoid_stream(
                std::string((const char *)content_labels_to_meoids._content, content_labels_to_meoids._size));
#else
        if (file_exists(labels_to_medoids))
        {
            std::ifstream medoid_stream(labels_to_medoids);
            assert(medoid_stream.is_open());
#endif
            std::string line, token;

            _filter_to_medoid_ids.clear();
            try
            {
                while (std::getline(medoid_stream, line))
                {
                    std::istringstream iss(line);
                    uint32_t cnt = 0;
                    std::vector<uint32_t> medoids;
                    LabelT label;
                    while (std::getline(iss, token, ','))
                    {
                        if (cnt == 0)
                            label = (LabelT)std::stoul(token);
                        else
                            medoids.push_back((uint32_t)stoul(token));
                        cnt++;
                    }
                    _filter_to_medoid_ids[label].swap(medoids);
                }
            }
            catch (std::system_error &e)
            {
                throw FileException(labels_to_medoids, e, __FUNCSIG__, __FILE__, __LINE__);
            }
        }
        std::string univ_label_file = std ::string(_disk_index_file) + "_universal_label.txt";

#ifdef EXEC_ENV_OLS
        if (files.fileExists(univ_label_file))
        {
            FileContent &content_univ_label = files.getContent(univ_label_file);
            std::stringstream universal_label_reader(
                std::string((const char *)content_univ_label._content, content_univ_label._size));
#else
        if (file_exists(univ_label_file))
        {
            std::ifstream universal_label_reader(univ_label_file);
            assert(universal_label_reader.is_open());
#endif
            std::string univ_label;
            universal_label_reader >> univ_label;
#ifndef EXEC_ENV_OLS
            universal_label_reader.close();
#endif
            LabelT label_as_num = (LabelT)std::stoul(univ_label);
            set_universal_label(label_as_num);
        }

#ifdef EXEC_ENV_OLS
        if (files.fileExists(dummy_map_file))
        {
            FileContent &content_dummy_map = files.getContent(dummy_map_file);
            std::stringstream dummy_map_stream(
                std::string((const char *)content_dummy_map._content, content_dummy_map._size));
#else
        if (file_exists(dummy_map_file))
        {
            std::ifstream dummy_map_stream(dummy_map_file);
            assert(dummy_map_stream.is_open());
#endif
            std::string line, token;

            while (std::getline(dummy_map_stream, line))
            {
                std::istringstream iss(line);
                uint32_t cnt = 0;
                uint32_t dummy_id;
                uint32_t real_id;
                while (std::getline(iss, token, ','))
                {
                    if (cnt == 0)
                        dummy_id = (uint32_t)stoul(token);
                    else
                        real_id = (uint32_t)stoul(token);
                    cnt++;
                }
                _dummy_pts.insert(dummy_id);
                _has_dummy_pts.insert(real_id);
                _dummy_to_real_map[dummy_id] = real_id;

                if (_real_to_dummy_map.find(real_id) == _real_to_dummy_map.end())
                    _real_to_dummy_map[real_id] = std::vector<uint32_t>();

                _real_to_dummy_map[real_id].emplace_back(dummy_id);
            }
#ifndef EXEC_ENV_OLS
            dummy_map_stream.close();
#endif
            diskann::cout << "Loaded dummy map" << std::endl;
        }
    }

#ifdef EXEC_ENV_OLS
    _pq_table.load_pq_centroid_bin(files, pq_table_bin.c_str(), nchunks_u64);
#else
    _pq_table.load_pq_centroid_bin(pq_table_bin.c_str(), nchunks_u64);
#endif

    diskann::cout << "Loaded PQ centroids and in-memory compressed vectors. #points: " << _num_points
                  << " #dim: " << _data_dim << " #aligned_dim: " << _aligned_dim << " #chunks: " << _n_chunks
                  << std::endl;

    if (_n_chunks > MAX_PQ_CHUNKS)
    {
        std::stringstream stream;
        stream << "Error loading index. Ensure that max PQ bytes for in-memory "
                  "PQ data does not exceed "
               << MAX_PQ_CHUNKS << std::endl;
        throw diskann::ANNException(stream.str(), -1, __FUNCSIG__, __FILE__, __LINE__);
    }

    std::string disk_pq_pivots_path = this->_disk_index_file + "_pq_pivots.bin";
#ifdef EXEC_ENV_OLS
    if (files.fileExists(disk_pq_pivots_path))
    {
        _use_disk_index_pq = true;
        // giving 0 chunks to make the _pq_table infer from the
        // chunk_offsets file the correct value
        _disk_pq_table.load_pq_centroid_bin(files, disk_pq_pivots_path.c_str(), 0);
#else
    if (file_exists(disk_pq_pivots_path))
    {
        _use_disk_index_pq = true;
        // giving 0 chunks to make the _pq_table infer from the
        // chunk_offsets file the correct value
        _disk_pq_table.load_pq_centroid_bin(disk_pq_pivots_path.c_str(), 0);
#endif
        _disk_pq_n_chunks = _disk_pq_table.get_num_chunks();
        _disk_bytes_per_point =
            _disk_pq_n_chunks * sizeof(uint8_t); // revising disk_bytes_per_point since DISK PQ is used.
        diskann::cout << "Disk index uses PQ data compressed down to " << _disk_pq_n_chunks << " bytes per point."
                      << std::endl;
    }

// read index metadata
#ifdef EXEC_ENV_OLS
    // This is a bit tricky. We have to read the header from the
    // disk_index_file. But  this is now exclusively a preserve of the
    // DiskPriorityIO class. So, we need to estimate how many
    // bytes are needed to store the header and read in that many using our
    // 'standard' aligned file reader approach.
    reader->open(_disk_index_file);
    this->setup_thread_data(num_threads);
    this->_max_nthreads = num_threads;

    char *bytes = getHeaderBytes();
    ContentBuf buf(bytes, HEADER_SIZE);
    std::basic_istream<char> index_metadata(&buf);
#else
    std::ifstream index_metadata(_disk_index_file, std::ios::binary);
#endif

    uint32_t nr, nc; // metadata itself is stored as bin format (nr is number of
                     // metadata, nc should be 1)
#define READ_U32(stream, val) stream.read(reinterpret_cast<char *>(&val), sizeof(uint32_t))
#define READ_U64(stream, val) stream.read(reinterpret_cast<char *>(&val), sizeof(uint64_t))
    READ_U32(index_metadata, nr);
    READ_U32(index_metadata, nc);

    uint64_t disk_nnodes;
    uint64_t disk_ndims; // can be disk PQ dim if disk_PQ is set to true
    READ_U64(index_metadata, disk_nnodes);
    READ_U64(index_metadata, disk_ndims);

    if (disk_nnodes != _num_points)
    {
        diskann::cout << "Mismatch in #points for compressed data file and disk "
                         "index file: "
                      << disk_nnodes << " vs " << _num_points << std::endl;
        return -1;
    }

    size_t medoid_id_on_file;
    READ_U64(index_metadata, medoid_id_on_file);
    READ_U64(index_metadata, _max_node_len);
    READ_U64(index_metadata, _nnodes_per_sector);
    _max_degree = ((_max_node_len - _disk_bytes_per_point) / sizeof(uint32_t)) - 1;

    if (_max_degree > defaults::MAX_GRAPH_DEGREE)
    {
        std::stringstream stream;
        stream << "Error loading index. Ensure that max graph degree (R) does "
                  "not exceed "
               << defaults::MAX_GRAPH_DEGREE << std::endl;
        throw diskann::ANNException(stream.str(), -1, __FUNCSIG__, __FILE__, __LINE__);
    }

    // setting up concept of frozen points in disk index for streaming-DiskANN
    READ_U64(index_metadata, this->_num_frozen_points);
    uint64_t file_frozen_id;
    READ_U64(index_metadata, file_frozen_id);
    if (this->_num_frozen_points == 1)
        this->_frozen_location = file_frozen_id;
    if (this->_num_frozen_points == 1)
    {
        diskann::cout << " Detected frozen point in index at location " << this->_frozen_location
                      << ". Will not output it at search time." << std::endl;
    }

    READ_U64(index_metadata, this->_reorder_data_exists);
    if (this->_reorder_data_exists)
    {
        if (this->_use_disk_index_pq == false)
        {
            throw ANNException("Reordering is designed for used with disk PQ "
                               "compression option",
                               -1, __FUNCSIG__, __FILE__, __LINE__);
        }
        READ_U64(index_metadata, this->_reorder_data_start_sector);
        READ_U64(index_metadata, this->_ndims_reorder_vecs);
        READ_U64(index_metadata, this->_nvecs_per_sector);
    }

    diskann::cout << "Disk-Index File Meta-data: ";
    diskann::cout << "# nodes per sector: " << _nnodes_per_sector;
    diskann::cout << ", max node len (bytes): " << _max_node_len;
    diskann::cout << ", max node degree: " << _max_degree << std::endl;

#ifdef EXEC_ENV_OLS
    delete[] bytes;
#else
    index_metadata.close();
#endif

#ifndef EXEC_ENV_OLS
    // open AlignedFileReader handle to index_file
    std::string index_fname(_disk_index_file);
    reader->open(index_fname);
    this->setup_thread_data(num_threads);
    this->_max_nthreads = num_threads;

#endif

#ifdef EXEC_ENV_OLS
    if (files.fileExists(medoids_file))
    {
        size_t tmp_dim;
        diskann::load_bin<uint32_t>(files, norm_file, medoids_file, _medoids, _num_medoids, tmp_dim);
#else
    if (file_exists(medoids_file))
    {
        size_t tmp_dim;
        diskann::load_bin<uint32_t>(medoids_file, _medoids, _num_medoids, tmp_dim);
#endif

        if (tmp_dim != 1)
        {
            std::stringstream stream;
            stream << "Error loading medoids file. Expected bin format of m times "
                      "1 vector of uint32_t."
                   << std::endl;
            throw diskann::ANNException(stream.str(), -1, __FUNCSIG__, __FILE__, __LINE__);
        }
#ifdef EXEC_ENV_OLS
        if (!files.fileExists(centroids_file))
        {
#else
        if (!file_exists(centroids_file))
        {
#endif
            diskann::cout << "Centroid data file not found. Using corresponding vectors "
                             "for the medoids "
                          << std::endl;
            use_medoids_data_as_centroids();
        }
        else
        {
            size_t num_centroids, aligned_tmp_dim;
#ifdef EXEC_ENV_OLS
            diskann::load_aligned_bin<float>(files, centroids_file, _centroid_data, num_centroids, tmp_dim,
                                             aligned_tmp_dim);
#else
            diskann::load_aligned_bin<float>(centroids_file, _centroid_data, num_centroids, tmp_dim, aligned_tmp_dim);
#endif
            if (aligned_tmp_dim != _aligned_dim || num_centroids != _num_medoids)
            {
                std::stringstream stream;
                stream << "Error loading centroids data file. Expected bin format "
                          "of "
                          "m times data_dim vector of float, where m is number of "
                          "medoids "
                          "in medoids file.";
                diskann::cerr << stream.str() << std::endl;
                throw diskann::ANNException(stream.str(), -1, __FUNCSIG__, __FILE__, __LINE__);
            }
        }
    }
    else
    {
        _num_medoids = 1;
        _medoids = new uint32_t[1];
        _medoids[0] = (uint32_t)(medoid_id_on_file);
        use_medoids_data_as_centroids();
    }

    std::string norm_file = std::string(_disk_index_file) + "_max_base_norm.bin";

#ifdef EXEC_ENV_OLS
    if (files.fileExists(norm_file) && metric == diskann::Metric::INNER_PRODUCT)
    {
        uint64_t dumr, dumc;
        float *norm_val;
        diskann::load_bin<float>(files, norm_val, dumr, dumc);
#else
    if (file_exists(norm_file) && metric == diskann::Metric::INNER_PRODUCT)
    {
        uint64_t dumr, dumc;
        float *norm_val;
        diskann::load_bin<float>(norm_file, norm_val, dumr, dumc);
#endif
        this->_max_base_norm = norm_val[0];
        diskann::cout << "Setting re-scaling factor of base vectors to " << this->_max_base_norm << std::endl;
        delete[] norm_val;
    }
    diskann::cout << "done.." << std::endl;
    return 0;
}

#ifdef USE_BING_INFRA
bool getNextCompletedRequest(std::shared_ptr<AlignedFileReader> &reader, IOContext &ctx, size_t size,
                             int &completedIndex)
{
    if ((*ctx.m_pRequests)[0].m_callback)
    {
        bool waitsRemaining = false;
        long completeCount = ctx.m_completeCount;
        do
        {
            for (int i = 0; i < size; i++)
            {
                auto ithStatus = (*ctx.m_pRequestsStatus)[i];
                if (ithStatus == IOContext::Status::READ_SUCCESS)
                {
                    completedIndex = i;
                    return true;
                }
                else if (ithStatus == IOContext::Status::READ_WAIT)
                {
                    waitsRemaining = true;
                }
            }

            // if we didn't find one in READ_SUCCESS, wait for one to complete.
            if (waitsRemaining)
            {
                WaitOnAddress(&ctx.m_completeCount, &completeCount, sizeof(completeCount), 100);
                // this assumes the knowledge of the reader behavior (implicit
                // contract). need better factoring?
            }
        } while (waitsRemaining);

        completedIndex = -1;
        return false;
    }
    else
    {
        reader->wait(ctx, completedIndex);
        return completedIndex != -1;
    }
}
#endif

template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::cached_beam_search(const T *query1, const uint64_t k_search, const uint64_t l_search,
                                                 uint64_t *indices, float *distances, const uint64_t beam_width,
                                                 const bool use_reorder_data, QueryStats *stats)
{
    cached_beam_search(query1, k_search, l_search, indices, distances, beam_width, std::numeric_limits<uint32_t>::max(),
                       use_reorder_data, stats);
}

template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::cached_beam_search(const T *query1, const uint64_t k_search, const uint64_t l_search,
                                                 uint64_t *indices, float *distances, const uint64_t beam_width,
                                                 const bool use_filter, const LabelT &filter_label,
                                                 const bool use_reorder_data, QueryStats *stats)
{
    cached_beam_search(query1, k_search, l_search, indices, distances, beam_width, use_filter, filter_label,
                       std::numeric_limits<uint32_t>::max(), use_reorder_data, stats);
}

template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::cached_beam_search(const T *query1, const uint64_t k_search, const uint64_t l_search,
                                                 uint64_t *indices, float *distances, const uint64_t beam_width,
                                                 const uint32_t io_limit, const bool use_reorder_data,
                                                 QueryStats *stats)
{
    LabelT dummy_filter = 0;
    cached_beam_search(query1, k_search, l_search, indices, distances, beam_width, false, dummy_filter, io_limit,
                       use_reorder_data, stats);
}

template <typename T, typename LabelT>
void PQFlashIndex<T, LabelT>::cached_beam_search(const T *query1, const uint64_t k_search, const uint64_t l_search,
                                                 uint64_t *indices, float *distances, const uint64_t beam_width,
                                                 const bool use_filter, const LabelT &filter_label,
                                                 const uint32_t io_limit, const bool use_reorder_data,
                                                 QueryStats *stats)
{

    uint64_t num_sector_per_nodes = DIV_ROUND_UP(_max_node_len, defaults::SECTOR_LEN);
    if (beam_width > num_sector_per_nodes * defaults::MAX_N_SECTOR_READS)
        throw ANNException("Beamwidth can not be higher than defaults::MAX_N_SECTOR_READS", -1, __FUNCSIG__, __FILE__,
                           __LINE__);

    ScratchStoreManager<SSDThreadData<T>> manager(this->_thread_data);
    auto data = manager.scratch_space();
    IOContext &ctx = data->ctx;
    auto query_scratch = &(data->scratch);
    auto pq_query_scratch = query_scratch->pq_scratch();
    // reset query scratch
    query_scratch->reset();
    // copy query to thread specific aligned and allocated memory (for distance
    // calculations we need aligned data)
    float query_norm = 0;
    T *aligned_query_T = query_scratch->aligned_query_T();
    float *query_float = pq_query_scratch->aligned_query_float;
    float *query_rotated = pq_query_scratch->rotated_query;

    // normalization step. for cosine, we simply normalize the query
    // for mips, we normalize the first d-1 dims, and add a 0 for last dim, since an extra coordinate was used to
    // convert MIPS to L2 search
    if (metric == diskann::Metric::INNER_PRODUCT || metric == diskann::Metric::COSINE)
    {
        uint64_t inherent_dim = (metric == diskann::Metric::COSINE) ? this->_data_dim : (uint64_t)(this->_data_dim - 1);
        for (size_t i = 0; i < inherent_dim; i++)
        {
            aligned_query_T[i] = query1[i];
            query_norm += query1[i] * query1[i];
        }
        if (metric == diskann::Metric::INNER_PRODUCT)
            aligned_query_T[this->_data_dim - 1] = 0;

        query_norm = std::sqrt(query_norm);

        for (size_t i = 0; i < inherent_dim; i++)
        {
            aligned_query_T[i] = (T)(aligned_query_T[i] / query_norm);
        }
        pq_query_scratch->initialize(this->_data_dim, aligned_query_T);
    }
    else
    {
        for (size_t i = 0; i < this->_data_dim; i++)
        {
            aligned_query_T[i] = query1[i];
        }
        pq_query_scratch->initialize(this->_data_dim, aligned_query_T);
    }

    // pointers to buffers for data
    T *data_buf = query_scratch->coord_scratch;
    _mm_prefetch((char *)data_buf, _MM_HINT_T1);

    // sector scratch
    char *sector_scratch = query_scratch->sector_scratch;
    uint64_t &sector_scratch_idx = query_scratch->sector_idx;
    const uint64_t num_sectors_per_node =
        _nnodes_per_sector > 0 ? 1 : DIV_ROUND_UP(_max_node_len, defaults::SECTOR_LEN);

    auto *linux_reader = dynamic_cast<LinuxAlignedFileReader*>(reader.get());
    const bool count_recovery_reads = stats && linux_reader && linux_reader->recovery_enabled();
    uint64_t previous_replica_reads = count_recovery_reads ? linux_reader->thread_replica_reads() : 0;
    PathSeedCache::Query path_query;
    const bool classify=_path_cache && node_diag::sampled();
    const int path_worker=_path_cache ? omp_get_thread_num() : 0;
    auto admit_node = [this](uint32_t id, const char* record) {
        auto pages = _nodes->admit(id, record);
        if (!pages.empty()) _path_cache->node_evicted(pages);
    };
    // query <-> PQ chunk centers distances
    _pq_table.preprocess_query(query_rotated); // center the query and rotate if
                                               // we have a rotation matrix
    float *pq_dists = pq_query_scratch->aligned_pqtable_dist_scratch;
    _pq_table.populate_chunk_distances(query_rotated, pq_dists);

    // query <-> neighbor list
    float *dist_scratch = pq_query_scratch->aligned_dist_scratch;
    uint8_t *pq_coord_scratch = pq_query_scratch->aligned_pq_coord_scratch;

    // lambda to batch compute query<-> node distances in PQ space
    auto compute_dists = [this, pq_coord_scratch, pq_dists](const uint32_t *ids, const uint64_t n_ids,
                                                            float *dists_out) {
        diskann::aggregate_coords(ids, n_ids, this->data, this->_n_chunks, pq_coord_scratch);
        diskann::pq_dist_lookup(pq_coord_scratch, n_ids, this->_n_chunks, pq_dists, dists_out);
    };
    Timer query_timer, io_timer; residual::CpuTimer cpu_timer;

    tsl::robin_set<uint64_t> &visited = query_scratch->visited;
    NeighborPriorityQueue &retset = query_scratch->retset;
    retset.reserve(l_search);
    std::vector<Neighbor> &full_retset = query_scratch->full_retset;

    static const bool prefilter_pq = [] {
        const char *value = std::getenv("NEIGHBORCACHE_PREFILTER_PQ");
        return value != nullptr && std::strcmp(value, "0") != 0;
    }();
    std::array<uint32_t, defaults::MAX_GRAPH_DEGREE> unseen_neighbors;
    auto prepare_pq_neighbors = [&](const uint32_t *&neighbors, uint64_t &count) {
        if (!prefilter_pq || count > unseen_neighbors.size())
            return false;

        // Keep the first occurrence in graph order for candidate insertion.
        uint64_t unseen_count = 0;
        for (uint64_t i = 0; i < count; ++i)
        {
            if (visited.insert(neighbors[i]).second)
                unseen_neighbors[unseen_count++] = neighbors[i];
        }
        neighbors = unseen_neighbors.data();
        count = unseen_count;
        return true;
    };

    if (_mem_index && !use_filter)
    {
        const size_t requested = std::min<uint64_t>(_mem_l, l_search);
        std::vector<uint32_t> starts(requested);
        std::vector<T *> unused_vectors;
        const size_t found = _mem_index->search_with_tags(query1, requested, _mem_l, starts.data(), nullptr,
                                                          unused_vectors);
        // Chunk the PQ calculation to fit the existing neighbor-distance scratch buffer.
        for (size_t offset = 0; offset < found; offset += defaults::MAX_GRAPH_DEGREE)
        {
            const size_t count = std::min<size_t>(found - offset, defaults::MAX_GRAPH_DEGREE);
            compute_dists(starts.data() + offset, count, dist_scratch);
            for (size_t i = 0; i < count; ++i)
            {
                const auto id = starts[offset + i];
                visited.insert(id);
                retset.insert(Neighbor(id, dist_scratch[i]));
                _hotness_profiler.on_node_visit(id);
            }
        }
    }
    if (retset.size() == 0)
    {
        uint32_t best_medoid = 0;
        float best_dist = (std::numeric_limits<float>::max)();
        if (!use_filter)
        {
            for (uint64_t cur_m = 0; cur_m < _num_medoids; cur_m++)
            {
                float cur_expanded_dist =
                    _dist_cmp_float->compare(query_float, _centroid_data + _aligned_dim * cur_m, (uint32_t)_aligned_dim);
                if (cur_expanded_dist < best_dist)
                {
                    best_medoid = _medoids[cur_m];
                    best_dist = cur_expanded_dist;
                }
            }
        }
        else
        {
            if (_filter_to_medoid_ids.find(filter_label) != _filter_to_medoid_ids.end())
            {
                const auto &medoid_ids = _filter_to_medoid_ids[filter_label];
                for (uint64_t cur_m = 0; cur_m < medoid_ids.size(); cur_m++)
                {
                    // for filtered index, we dont store global centroid data as for unfiltered index, so we use PQ distance
                    // as approximation to decide closest medoid matching the query filter.
                    compute_dists(&medoid_ids[cur_m], 1, dist_scratch);
                    float cur_expanded_dist = dist_scratch[0];
                    if (cur_expanded_dist < best_dist)
                    {
                        best_medoid = medoid_ids[cur_m];
                        best_dist = cur_expanded_dist;
                    }
                }
            }
            else
            {
                throw ANNException("Cannot find medoid for specified filter.", -1, __FUNCSIG__, __FILE__, __LINE__);
            }
        }

        compute_dists(&best_medoid, 1, dist_scratch);
        retset.insert(Neighbor(best_medoid, dist_scratch[0]));
        visited.insert(best_medoid);
        this->_hotness_profiler.on_node_visit(best_medoid);
    }

    uint32_t cmps = 0;
    uint32_t hops = 0;
    uint32_t num_ios = 0;
    std::unordered_set<uint64_t> demand_pages;

    struct ExpandedNode
    {
        Neighbor candidate;
        const char *record = nullptr;
        uint64_t parent_dedup_own = UINT64_MAX;
        uint64_t split_page=UINT64_MAX;
        unsigned split_slot=0;
        SplitVectorQuery::Ticket vector_ticket{};
        bool from_disk=false;
        bool resident = false;
        bool prepared = false;
        float distance = 0;
        const T *static_coords = nullptr;
        std::pair<uint32_t, uint32_t *> static_neighbors{};
    };
    std::vector<std::vector<char>> copies;
    if (_nodes)
        copies.resize(beam_width, std::vector<char>(_max_node_len));
    std::vector<ExpandedNode> beam;
    std::vector<PathSeedCache::Request> disk;
    std::vector<size_t> disk_slots;
    std::vector<PathSeedCache::Location> pins;
    std::vector<AlignedRead> base_reads;
    std::vector<uint64_t> sectors;
    std::vector<size_t> base_slots;
    std::vector<FdAlignedRead> combined;
    PathSeedCache::ParentMemo parent_memo;
    std::vector<float> resident_pq;
    if (_path_cache)
    {
        disk.reserve(beam_width);
        disk_slots.reserve(beam_width);
        pins.reserve(beam_width);
        combined.reserve(beam_width);
        if (!prefilter_pq)
            resident_pq.resize(size_t(beam_width) * _max_degree);
    }
    beam.reserve(beam_width);
    base_reads.reserve(beam_width);
    sectors.reserve(beam_width);
    base_slots.reserve(beam_width);

    auto coordinates = [](const ExpandedNode &entry) {
        return entry.record ? entry.record : reinterpret_cast<const char *>(entry.static_coords);
    };
    auto neighborhood = [&](const ExpandedNode &entry) {
        if (!entry.record) return entry.static_neighbors;
        auto list = offset_to_node_nhood(const_cast<char *>(entry.record));
        return std::make_pair(*list, list + 1);
    };
    auto exact_distance = [&](const char *coords) {
        std::memcpy(data_buf, coords, _disk_bytes_per_point);
        if (!_use_disk_index_pq)
            return _dist_cmp->compare(aligned_query_T, data_buf, (uint32_t)_aligned_dim);
        if (metric == diskann::Metric::INNER_PRODUCT)
            return _disk_pq_table.inner_product(query_float, reinterpret_cast<uint8_t *>(data_buf));
        return _disk_pq_table.l2_distance(query_float, reinterpret_cast<uint8_t *>(data_buf));
    };
    // The existing frontier dump is used as a full expansion trace only for validation.
    static const bool audit_expansion=std::getenv("MERIT_SPLIT_AUDIT_EXPANSIONS")!=nullptr;
    SplitVectorQuery vec;
    auto attach_list=[&](ExpandedNode& entry,const PathSeedCache::Location& loc,bool read){
        auto list=_path_cache->list(loc);
        entry.static_neighbors={list[0],const_cast<uint32_t*>(list+1)};
        entry.split_page=loc.p->pos; entry.split_slot=loc.slot;entry.from_disk=read;
        if(loc.submitted)vec.consumed.try_emplace(loc.p->pos,0);
        auto it=vec.consumed.find(loc.p->pos);
        if(it!=vec.consumed.end())++it->second;
    };
    auto complete_vector=[&](size_t index,const char* coords,bool insert){
        auto& rec=path_query.records.at(index);
        if(rec.data.data()!=coords)memcpy(rec.data.data(),coords,_disk_bytes_per_point);
        full_retset.at(index).distance=exact_distance(rec.data.data());
        if(insert)admit_node(rec.node,rec.data.data());
    };
    // The read path may hold D-page pins. Delay N-cache mutations until it releases them.
    std::vector<size_t> window_admissions;
    const std::function<void()> score_previous=[&] {
        auto finish=[&](size_t index,const char* coords,bool insert){
            complete_vector(index,coords,false);
            if(insert) window_admissions.push_back(index);
        };
        vec.window(finish);
    };
    auto compute_resident = [&] {
        for (size_t i = 0; i < beam.size(); ++i)
        {
            auto &entry = beam[i];
            if (!entry.resident) continue;
            auto [count, neighbors] = neighborhood(entry);
            if (count > _max_degree) continue; // Validated in expansion order below.
            if(entry.split_page==UINT64_MAX)entry.distance = exact_distance(coordinates(entry));
            if (!prefilter_pq && count)
                compute_dists(neighbors, count, resident_pq.data() + i * _max_degree);
            entry.prepared = true;
        }
    };
    const std::function<void()> no_work;
    const std::function<void()> prepare_resident = _path_cache ? std::function<void()>(compute_resident) : no_work;
    while (retset.has_unexpanded_node() && num_ios < io_limit)
    {
        vec.begin_beam();
        beam.clear();
        disk.clear();
        disk_slots.clear();
        pins.clear();
        base_reads.clear();
        sectors.clear();
        base_slots.clear();
        combined.clear();
        if (stats && _record_hop_frontier)
        {
            stats->hop_frontier_trace.emplace_back();
            stats->hop_frontier_trace.back().hop = hops;
        }
        residual::Scope beam_time(residual::Beam);
        while (beam.size() < beam_width && retset.has_unexpanded_node())
        {
            auto candidate = retset.closest_unexpanded();
            const auto id = candidate.id;
            const size_t i = beam.size();
            beam.push_back({candidate});
            if (stats)
                ++stats->n_beam_lookups;
            if (_count_visited_nodes)
                reinterpret_cast<std::atomic<uint32_t> &>(_node_visit_counter[id].second).fetch_add(1);
            residual::Scope node_lookup(residual::Nlookup);
            bool node_hit = _nodes && _nodes->lookup(id, copies[i].data());
            node_lookup.stop();
            if (node_hit)
            {
                if(classify){
                    const auto shadow=_path_cache->lookup(id,candidate.nc_parent,path_worker,nullptr,true);
                    path_query.sources.push_back(shadow.credited<0 ? node_diag::n_other :
                      (shadow.credited==0 ? node_diag::n_leaf : node_diag::n_internal));
                }
                beam.back().resident = true;
                beam.back().record = copies[i].data();
                if (stats)
                    ++stats->n_cache_hits;
                continue;
            }
            auto it = _nhood_cache.find(id);
            if (it != _nhood_cache.end())
            {
                beam.back().resident = true;
                if(classify)path_query.sources.push_back(node_diag::n_static);
                beam.back().static_coords = _coord_cache.at(id);
                beam.back().static_neighbors = it->second;
                if (stats)
                    ++stats->n_cache_hits;
                continue;
            }
            if (_path_cache)
            {
                residual::Scope directory_lookup(residual::Dlookup);
                if (stats)
                    ++stats->n_neighborcache_dcache_demand_probes;
                auto loc = _path_cache->lookup(id, candidate.nc_parent, path_worker, &parent_memo);
                if(loc.owner==id && loc.p && (loc.lease || loc.credited>=0))
                    beam.back().parent_dedup_own=loc.p->pos;
                if(loc.p)
                    beam.back().vector_ticket=vec.prepare(*_path_cache,loc.p->pos,loc.slot);
                if (loc.image.bytes)
                {
                    if(classify)path_query.sources.push_back(loc.credited<0 ? node_diag::pf_other : (loc.credited==0 ? node_diag::pf_leaf : node_diag::pf_internal));
                    pins.push_back(loc);
                    beam.back().resident = true;
                    if(loc.p)attach_list(beam.back(),loc,false);
                    else beam.back().record = _path_cache->record(loc);
                    if (stats)
                        ++stats->n_neighborcache_prefetch_hits;
                    continue;
                }
                if (loc.p)
                {
                    if (stats)
                    {
                        ++stats->n_neighborcache_dcache_demand_hits;
                        ++stats->n_neighborcache_dcache_seed_hits;
                        demand_pages.insert(loc.p->pos);
                    }
                    if(classify)path_query.sources.push_back(loc.lease->role==0 ? node_diag::d_leaf : node_diag::d_internal);
                    disk.push_back({id, loc});
                    disk_slots.push_back(i);
                    if (stats && _record_hop_frontier)
                        stats->hop_frontier_trace.back().neighborcache_nodes.push_back(id);
                    continue;
                }
            }
            if(classify)path_query.sources.push_back(node_diag::base);
            auto sector = get_node_sector(id);
            char *buffer = sector_scratch + base_reads.size() * num_sectors_per_node * defaults::SECTOR_LEN;
            base_reads.emplace_back(sector * defaults::SECTOR_LEN, num_sectors_per_node * defaults::SECTOR_LEN, buffer);
            beam.back().record = offset_to_node(buffer, id);
            sectors.push_back(sector);
            base_slots.push_back(i);
            query_scratch->read_sectors.insert(sector);
            if (stats && _record_base_frontier && !audit_expansion)
                stats->base_frontier_nodes.push_back(id);
            if (stats && _record_hop_frontier)
            {
                auto &trace = stats->hop_frontier_trace.back();
                trace.base_nodes.push_back(id);
                trace.physical_reads.push_back({false, sector, static_cast<uint16_t>(num_sectors_per_node)});
            }
            if (stats && _query_sector_cache_enabled)
                query_scratch->disk_read_sector_order.push_back(sector);
        }
        beam_time.stop();
        vec.submit_before_graph();
        if (!base_reads.empty() || !disk.empty())
        {
            residual::Scope read_time(residual::ReadPath);
            io_timer.reset();
            unsigned d_reads = 0;
            const bool overlap = _path_cache && beam.size() > base_reads.size() + disk.size();
            const auto& idle_work=vec.window_available() ? score_previous : no_work;
            if (disk.empty() && !overlap && !idle_work)
                reader->read(base_reads, ctx);
            else
            {
                int fd = static_cast<LinuxAlignedFileReader *>(reader.get())->get_file_desc();
                for (auto &r : base_reads)
                    combined.emplace_back(fd, r.offset, r.len, r.buf);
                if (disk.empty())
                    reader->read_multi_with_work(combined, ctx, overlap ? prepare_resident : no_work, idle_work);
                else
                    d_reads = _path_cache->fetch(disk, path_worker, ctx, *reader, combined,
                                                 overlap ? prepare_resident : no_work, idle_work);
            }
            num_ios += base_reads.size() + d_reads;
            if (stats)
            {
                auto elapsed = io_timer.elapsed();
                stats->io_us += elapsed;
                stats->n_disk_reads += base_reads.size() + d_reads;
                stats->n_ios += base_reads.size() + disk.size();
                stats->n_4k += base_reads.size() * num_sectors_per_node + d_reads;
                stats->n_neighborcache_dyn_disk_reads += d_reads;
                stats->n_neighborcache_disk_reads += d_reads;
                stats->n_neighborcache_dyn_hits += disk.size();
                ++stats->n_hops;
                if (!sectors.empty())
                    record_disk_read_batch_stats(stats, elapsed, sectors, get_node_sector(_num_points - 1));
            }
            for (size_t j = 0; j < disk.size(); ++j)
            {
                auto &r = disk[j];
                attach_list(beam[disk_slots[j]],r.location,true);
            }
        }
        for(auto idx:window_admissions) {
            const auto& record=path_query.records[idx];
            admit_node(record.node,record.data.data());
        }
        window_admissions.clear();
        if (_hotness_profiler.enabled() && !base_slots.empty())
        {
            std::vector<uint32_t> base;
            for (auto i : base_slots)
                base.push_back(beam[i].candidate.id);
            _hotness_profiler.on_neighborcache_hop_frontier(base);
        }
        residual::Scope expansion(residual::Expand);
        size_t next_base = 0;
        for (size_t i = 0; i < beam.size(); ++i)
        {
            const auto &entry = beam[i];
            uint32_t id = entry.candidate.id, parent = entry.candidate.nc_parent;
            const char *coords = coordinates(entry);
            auto [count, ids] = neighborhood(entry);
            const uint32_t *neighbors = ids;
            if (count > _max_degree)
                throw std::runtime_error("Invalid cached neighborhood");
            if (_path_cache)
            {
                residual::Scope capture(residual::PathRecord);
                path_query.add(id, parent, coords, _disk_bytes_per_point, neighbors, count, _max_node_len);
                path_query.records.back().own_page=entry.parent_dedup_own;
            }
            if (next_base < base_slots.size() && base_slots[next_base] == i)
            {
                residual::Scope admission(residual::NinsertBase);
                if (_nodes)
                    admit_node(id, entry.record);
                ++next_base;
            }
            if (stats && _record_base_frontier && audit_expansion) stats->base_frontier_nodes.push_back(id);
            _hotness_profiler.on_node_expand(id);
            if (parent != UINT32_MAX)
                _hotness_profiler.on_directed_edge(parent, id);
            if(entry.split_page!=UINT64_MAX){
                const size_t index=full_retset.size();
                full_retset.emplace_back(id,0);
                vec.request(entry.vector_ticket,*_path_cache,entry.split_page,entry.split_slot,index,entry.from_disk,
                            path_query.records.back().data.data(),complete_vector);
            }else full_retset.emplace_back(id, entry.prepared ? entry.distance : exact_distance(coords));
        }
        vec.progress(false,complete_vector);
        for(size_t i=0; i<beam.size(); ++i) {
            const auto& entry=beam[i];
            const auto id=entry.candidate.id;
            auto [count, ids]=neighborhood(entry);
            const uint32_t* neighbors=ids;
            uint64_t size = count;
            cpu_timer.reset();
            bool prefiltered = prepare_pq_neighbors(neighbors, size);
            const float *distances = dist_scratch;
            if (entry.prepared && !prefilter_pq && size)
                distances = resident_pq.data() + i * _max_degree;
            else
                compute_dists(neighbors, size, dist_scratch);
            if (stats)
                stats->n_cmps += size;
            for (size_t j = 0; j < size; ++j)
            {
                uint32_t child = neighbors[j];
                if (!prefiltered && !visited.insert(child).second)
                    continue;
                _hotness_profiler.on_node_visit(child);
                if (!use_filter && _dummy_pts.count(child))
                    continue;
                if (use_filter && !point_has_label(child, filter_label) &&
                    (!_use_universal_label || !point_has_label(child, _universal_filter_label)))
                    continue;
                Neighbor candidate(child, distances[j]);
                candidate.nc_parent = id;
                retset.insert(candidate);
                ++cmps;
            }
            if (stats)
                stats->cpu_us += cpu_timer.elapsed();
        }
        // Keep any submitted pages in flight across the next hop.
        ++hops;
    }
    vec.finish_tail(complete_vector);
    if(stats){
        stats->n_disk_reads+=vec.reads;
        stats->n_4k+=vec.reads;
        stats->n_ios+=vec.reads;
        stats->io_us+=vec.wait_ns/1000;
    }
    if (_path_cache)
    {
        residual::Scope commit_time(residual::Commit);
        pins.clear();
        disk.clear();
        if(classify){
            auto& q=path_query; if(q.sources.size()!=q.records.size())throw std::logic_error("audit sources");
            std::vector<unsigned char> parent(q.records.size());
            for(auto& r:q.records)if(r.parent!=UINT32_MAX)parent[q.index.at(r.parent)]=1;
            unsigned w=node_diag::query_id/500000;
            std::lock_guard lock(node_diag::gate);++node_diag::sampled_queries[w];
            for(size_t i=0;i<q.records.size();++i)
              ++node_diag::table[w][q.records[i].depth>=3][parent[i]][q.sources[i]];
        }
        _path_cache->commit(path_query, path_worker, ctx);
    }
    // re-sort by distance
    std::sort(full_retset.begin(), full_retset.end());

    if (use_reorder_data)
    {
        if (!(this->_reorder_data_exists))
        {
            throw ANNException("Requested use of reordering data which does "
                               "not exist in index "
                               "file",
                               -1, __FUNCSIG__, __FILE__, __LINE__);
        }

        std::vector<AlignedRead> vec_read_reqs;

        if (full_retset.size() > k_search * FULL_PRECISION_REORDER_MULTIPLIER)
            full_retset.erase(full_retset.begin() + k_search * FULL_PRECISION_REORDER_MULTIPLIER, full_retset.end());

        for (size_t i = 0; i < full_retset.size(); ++i)
        {
            // MULTISECTORFIX
            vec_read_reqs.emplace_back(VECTOR_SECTOR_NO(((size_t)full_retset[i].id)) * defaults::SECTOR_LEN,
                                       defaults::SECTOR_LEN, sector_scratch + i * defaults::SECTOR_LEN);

            if (stats != nullptr)
            {
                stats->n_4k++;
                stats->n_ios++;
            }
        }

        io_timer.reset();
#ifdef USE_BING_INFRA
        reader->read(vec_read_reqs, ctx, true); // async reader windows.
#else
        reader->read(vec_read_reqs, ctx); // synchronous IO linux
#endif
        if (stats != nullptr)
        {
            stats->io_us += io_timer.elapsed();
        }

        for (size_t i = 0; i < full_retset.size(); ++i)
        {
            auto id = full_retset[i].id;
            // MULTISECTORFIX
            auto location = (sector_scratch + i * defaults::SECTOR_LEN) + VECTOR_SECTOR_OFFSET(id);
            full_retset[i].distance = _dist_cmp->compare(aligned_query_T, (T *)location, (uint32_t)this->_data_dim);
        }

        std::sort(full_retset.begin(), full_retset.end());
    }

    if (count_recovery_reads) {
        const auto extra = linux_reader->thread_replica_reads() - previous_replica_reads;
        stats->n_disk_reads += extra;
        stats->n_4k += extra;
        stats->n_replica_reads += extra;
    }
    // copy k_search values
    for (uint64_t i = 0; i < k_search; i++)
    {
        indices[i] = full_retset[i].id;
        auto key = (uint32_t)indices[i];
        if (_dummy_pts.find(key) != _dummy_pts.end())
        {
            indices[i] = _dummy_to_real_map[key];
        }

        if (distances != nullptr)
        {
            distances[i] = full_retset[i].distance;
            if (metric == diskann::Metric::INNER_PRODUCT)
            {
                // flip the sign to convert min to max
                distances[i] = (-distances[i]);
                // rescale to revert back to original norms (cancelling the
                // effect of base and query pre-processing)
                if (_max_base_norm != 0)
                    distances[i] *= (_max_base_norm * query_norm);
            }
        }
    }

#ifdef USE_BING_INFRA
    ctx.m_completeCount = 0;
#endif

    if (stats != nullptr)
    {
        stats->n_unique_neighborcache_sectors = demand_pages.size();
        stats->n_unique_sectors = (unsigned)query_scratch->read_sectors.size();
        stats->total_us = (float)query_timer.elapsed();
        if (_query_sector_cache_enabled)
        {
            const auto &seq = query_scratch->disk_read_sector_order;
            for (size_t i = 1; i < seq.size(); i++)
            {
                const uint64_t a = seq[i - 1];
                const uint64_t b = seq[i];
                const uint64_t d = (a >= b) ? (a - b) : (b - a);
                stats->sum_abs_sector_jump += d;
                stats->n_sector_jump_samples++;
                if (d <= 8)
                    stats->n_sector_jump_le8++;
                if (d > stats->max_sector_jump)
                    stats->max_sector_jump = d;
            }
        }
    }
}

// range search returns results of all neighbors within distance of range.
// indices and distances need to be pre-allocated of size l_search and the
// return value is the number of matching hits.
template <typename T, typename LabelT>
uint32_t PQFlashIndex<T, LabelT>::range_search(const T *query1, const double range, const uint64_t min_l_search,
                                               const uint64_t max_l_search, std::vector<uint64_t> &indices,
                                               std::vector<float> &distances, const uint64_t min_beam_width,
                                               QueryStats *stats)
{
    uint32_t res_count = 0;

    bool stop_flag = false;

    uint32_t l_search = (uint32_t)min_l_search; // starting size of the candidate list
    while (!stop_flag)
    {
        indices.resize(l_search);
        distances.resize(l_search);
        uint64_t cur_bw = min_beam_width > (l_search / 5) ? min_beam_width : l_search / 5;
        cur_bw = (cur_bw > 100) ? 100 : cur_bw;
        for (auto &x : distances)
            x = std::numeric_limits<float>::max();
        this->cached_beam_search(query1, l_search, l_search, indices.data(), distances.data(), cur_bw, false, stats);
        for (uint32_t i = 0; i < l_search; i++)
        {
            if (distances[i] > (float)range)
            {
                res_count = i;
                break;
            }
            else if (i == l_search - 1)
                res_count = l_search;
        }
        if (res_count < (uint32_t)(l_search / 2.0))
            stop_flag = true;
        l_search = l_search * 2;
        if (l_search > max_l_search)
            stop_flag = true;
    }
    indices.resize(res_count);
    distances.resize(res_count);
    return res_count;
}

template <typename T, typename LabelT> uint64_t PQFlashIndex<T, LabelT>::get_data_dim()
{
    return _data_dim;
}

template <typename T, typename LabelT> diskann::Metric PQFlashIndex<T, LabelT>::get_metric()
{
    return this->metric;
}

#ifdef EXEC_ENV_OLS
template <typename T, typename LabelT> char *PQFlashIndex<T, LabelT>::getHeaderBytes()
{
    IOContext &ctx = reader->get_ctx();
    AlignedRead readReq;
    readReq.buf = new char[PQFlashIndex<T, LabelT>::HEADER_SIZE];
    readReq.len = PQFlashIndex<T, LabelT>::HEADER_SIZE;
    readReq.offset = 0;

    std::vector<AlignedRead> readReqs;
    readReqs.push_back(readReq);

    reader->read(readReqs, ctx, false);

    return (char *)readReq.buf;
}
#endif

template <typename T, typename LabelT>
std::vector<std::uint8_t> PQFlashIndex<T, LabelT>::get_pq_vector(std::uint64_t vid)
{
    std::uint8_t *pqVec = &this->data[vid * this->_n_chunks];
    return std::vector<std::uint8_t>(pqVec, pqVec + this->_n_chunks);
}

template <typename T, typename LabelT> std::uint64_t PQFlashIndex<T, LabelT>::get_num_points()
{
    return _num_points;
}

template <typename T, typename LabelT> std::uint64_t PQFlashIndex<T, LabelT>::get_max_degree()
{
    return _max_degree;
}

namespace
{
uint64_t read_host_mem_total_bytes()
{
    std::ifstream in("/proc/meminfo");
    if (!in.is_open())
        return 0;
    std::string key;
    uint64_t kb = 0;
    while (in >> key)
    {
        if (key == "MemTotal:")
        {
            in >> kb;
            break;
        }
        in.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
    return kb * 1024ULL;
}
} // namespace

template <typename T, typename LabelT> uint64_t PQFlashIndex<T, LabelT>::bytes_per_cached_node() const
{
    const uint64_t coord_bytes = _aligned_dim * sizeof(T);
    const uint64_t nhood_bytes = (_max_degree + 1) * sizeof(uint32_t);
    const uint64_t map_overhead = 64;
    return coord_bytes + nhood_bytes + map_overhead;
}

template <typename T, typename LabelT>
uint64_t PQFlashIndex<T, LabelT>::estimate_baseline_resident_bytes(uint32_t num_threads) const
{
    uint64_t bytes = 0;
    bytes += _num_points * _n_chunks;
    bytes += 256ULL * _data_dim * sizeof(float) * 4ULL;
    if (_use_disk_index_pq)
        bytes += 256ULL * _data_dim * sizeof(float) * 2ULL;
    bytes += _num_medoids * (_aligned_dim * sizeof(float) + sizeof(uint32_t));
    const uint64_t per_thread =
        defaults::MAX_N_SECTOR_READS * defaults::SECTOR_LEN + _aligned_dim * sizeof(T) +
        defaults::MAX_GRAPH_DEGREE * sizeof(float) + _aligned_dim * sizeof(float) * 2ULL + (1ULL << 20);
    bytes += static_cast<uint64_t>(num_threads) * per_thread;
    if (_pts_to_label_offsets != nullptr)
        bytes += (_num_points + 1) * sizeof(uint32_t);
    return bytes;
}

template <typename T, typename LabelT>
int PQFlashIndex<T, LabelT>::plan_neighborcache_memory_cache(double neighborcache_memory_gb, double host_memory_gb, double reserve_gb,
                                                     uint32_t num_threads, uint64_t &out_max_nodes,
                                                     std::string &report) const
{
    out_max_nodes = 0;
    report.clear();
    if (neighborcache_memory_gb <= 0.0)
    {
        report = "neighborcache_memory_gb <= 0; NEIGHBORCACHE memory cache disabled.";
        return 0;
    }

    const uint64_t host_bytes =
        (host_memory_gb > 0.0) ? static_cast<uint64_t>(host_memory_gb * (1024.0 * 1024.0 * 1024.0))
                               : read_host_mem_total_bytes();
    if (host_bytes == 0)
    {
        report = "Failed to determine host memory size.";
        return -1;
    }

    const uint64_t reserve_bytes =
        (reserve_gb > 0.0) ? static_cast<uint64_t>(reserve_gb * (1024.0 * 1024.0 * 1024.0)) : 0;
    const uint64_t baseline = estimate_baseline_resident_bytes(num_threads);
    const uint64_t per_node = bytes_per_cached_node();
    const uint64_t requested = static_cast<uint64_t>(neighborcache_memory_gb * (1024.0 * 1024.0 * 1024.0));

    uint64_t residual = 0;
    if (host_bytes > baseline + reserve_bytes)
        residual = host_bytes - baseline - reserve_bytes;

    std::ostringstream oss;
    oss.setf(std::ios::fixed);
    oss.precision(2);
    oss << "NEIGHBORCACHE memory budget:\n"
        << "  host_total          = " << (host_bytes / (1024.0 * 1024.0 * 1024.0)) << " GB\n"
        << "  baseline_index      = " << (baseline / (1024.0 * 1024.0 * 1024.0))
        << " GB (PQ + pivots + thread scratch estimate)\n"
        << "  reserve             = " << (reserve_bytes / (1024.0 * 1024.0 * 1024.0)) << " GB\n"
        << "  residual_for_cache  = " << (residual / (1024.0 * 1024.0 * 1024.0)) << " GB\n"
        << "  requested_cache     = " << neighborcache_memory_gb << " GB\n"
        << "  bytes_per_node      = " << per_node << " B"
        << " (aligned_dim=" << _aligned_dim << ", max_degree=" << _max_degree << ")";

    if (requested > residual)
    {
        oss << "\nERROR: requested NEIGHBORCACHE memory cache (" << neighborcache_memory_gb
            << " GB) exceeds residual budget (" << (residual / (1024.0 * 1024.0 * 1024.0))
            << " GB). Reduce --neighborcache_memory_gb.";
        report = oss.str();
        return -1;
    }

    out_max_nodes = (per_node > 0) ? (requested / per_node) : 0;
    const uint64_t residual_cap = (per_node > 0) ? (residual / per_node) : 0;
    if (out_max_nodes > _num_points)
        out_max_nodes = _num_points;
    if (out_max_nodes > residual_cap)
        out_max_nodes = residual_cap;
    if (out_max_nodes == 0)
    {
        oss << "\nERROR: requested cache too small to hold even one node entry.";
        report = oss.str();
        return -1;
    }

    oss << "\n  max_nodes_in_residual = " << std::min<uint64_t>(residual_cap, _num_points)
        << "\n  selected_nodes      = " << out_max_nodes << "\n"
        << "  approx_cache_bytes  = " << ((out_max_nodes * per_node) / (1024.0 * 1024.0 * 1024.0)) << " GB";
    report = oss.str();
    return 0;
}


template<typename T,typename LabelT>
void PQFlashIndex<T,LabelT>::enable_path_cache(uint64_t capacity,const std::string& prefix) {
    if(!_max_node_len || _max_node_len>2048 || _disk_bytes_per_point%4)
        throw std::invalid_argument("Path cache requires aligned neighborhoods and at least two records per page");
    const char* n=std::getenv("NEIGHBORCACHE_SHARED_PAGE_CACHE_PAGES");
    auto nodes=std::make_unique<NeighborCacheNodes>(capacity,_max_node_len);
    auto pages=std::make_unique<PathSeedCache>(prefix+"_pathseed.data",_max_node_len,n?std::stoul(n):3200,
                                                neighborcache_pin_background_thread,_nnodes_per_sector);
    pages->set_node_cache(nodes.get(),_disk_bytes_per_point);
    _nodes=std::move(nodes);
    _path_cache=std::move(pages);
}
template <typename T, typename LabelT> void PQFlashIndex<T, LabelT>::enable_access_profile(bool enable)
{
    _hotness_profiler.set_enabled(enable);
}

template <typename T, typename LabelT> void PQFlashIndex<T, LabelT>::reset_access_profile()
{
    _hotness_profiler.reset();
    _hotness_profiler.set_enabled(true);
}

template <typename T, typename LabelT> void PQFlashIndex<T, LabelT>::enable_query_sector_cache(bool enable)
{
    _query_sector_cache_enabled = enable;
}
template <typename T, typename LabelT> void PQFlashIndex<T, LabelT>::enable_base_frontier_recording(bool enable)
{
    _record_base_frontier = enable;
}

template <typename T, typename LabelT> void PQFlashIndex<T, LabelT>::enable_hop_frontier_recording(bool enable)
{
    _record_hop_frontier = enable;
}

template <typename T, typename LabelT> int PQFlashIndex<T, LabelT>::save_access_profile(const std::string &output_prefix) const
{
    return _hotness_profiler.save(output_prefix);
}

template <typename T, typename LabelT> void PQFlashIndex<T, LabelT>::print_access_profile_cdf() const
{
    _hotness_profiler.print_cdf_summary();
}

// The cache-only facade instantiates the methods it uses in its own TU.
template class PQFlashIndex<uint8_t>;
template class PQFlashIndex<int8_t>;
template class PQFlashIndex<float>;
template class PQFlashIndex<uint8_t, uint16_t>;
template class PQFlashIndex<int8_t, uint16_t>;
template class PQFlashIndex<float, uint16_t>;
}
