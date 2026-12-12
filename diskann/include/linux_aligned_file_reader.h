// Copyright (c) Microsoft Corporation. All rights reserved.
// Licensed under the MIT license.

#pragma once
#ifndef _WINDOWS

#include "aligned_file_reader.h"
#include <memory>

class LinuxReadRecovery;

class LinuxAlignedFileReader : public AlignedFileReader
{
  private:
    uint64_t file_sz;
    std::unique_ptr<LinuxReadRecovery> recovery;
    static thread_local uint64_t replica_reads;
    FileHandle file_desc;
    int odd_fd = -1;
    io_context_t bad_ctx = (io_context_t)-1;

  public:
    uint64_t thread_replica_reads() const { return replica_reads; }
    bool recovery_enabled() const { return bool(recovery); }
    int get_file_desc() const
    {
        return static_cast<int>(file_desc);
    }
    LinuxAlignedFileReader();
    ~LinuxAlignedFileReader();

    IOContext &get_ctx();

    // register thread-id for a context
    void register_thread();

    // de-register thread-id for a context
    void deregister_thread();
    void deregister_all_threads();

    // Open & close ops
    // Blocking calls
    void open(const std::string &fname);
    void close();

    // process batch of aligned requests in parallel
    // NOTE :: blocking call
    void read(std::vector<AlignedRead> &read_reqs, IOContext &ctx, bool async = false) override;

    void read_multi(std::vector<FdAlignedRead> &read_reqs, IOContext &ctx) override;
    void read_multi_with_work(std::vector<FdAlignedRead> &reqs, IOContext &ctx,
                              const std::function<void()> &work, const std::function<void()> &while_pending = {}) override;
};

// Per-request / per-batch read latency histogram, enabled by NEIGHBORCACHE_IO_LAT_PROFILE=1.
void neighborcache_io_latency_report();

#endif
