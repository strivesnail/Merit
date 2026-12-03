// Internal to the Linux reader. Recovery uses the immutable graph on the other SSD.
#pragma once
#include <array>
#include <chrono>
#include <iostream>
#include <map>
#include <memory>
#include <system_error>
#include <sys/stat.h>

class LinuxReadRecovery
{
    static constexpr unsigned page_size = 4096, max_batch = 8, max_members = 10, depth = 128;
    using Clock = std::chrono::steady_clock;

    struct Replica
    {
        int fd;
        struct stat info{};
        explicit Replica(const char *path) : fd(::open(path, O_RDONLY | O_DIRECT | O_CLOEXEC))
        {
            if (fd < 0) throw std::system_error(errno, std::generic_category(), path);
            if (::fstat(fd, &info) < 0) {
                int error = errno;
                ::close(fd);
                throw std::system_error(error, std::generic_category(), path);
            }
        }
        ~Replica() { ::close(fd); }
    };

    Replica full, odd_copy;
    int even_fd, odd_fd;
    struct Read
    {
        iocb cb{};
        uint64_t batch = 0;
        unsigned slot = 0, member_offset = 0;
        // -1 is the primary, -2 is a full base-page replica, >=0 is a D-page member.
        int member = -1;
    };
    struct alignas(page_size) Buffer { char data[page_size]; };
    struct Worker
    {
        io_context_t ctx = nullptr;
        std::array<Buffer, depth> buffers;
        std::array<Read, depth> reads;
        std::array<unsigned, depth> free;
        unsigned available = depth;
        uint64_t batch = 0, extra = 0, recovered = 0;
        std::map<int, dev_t> devices;

        Worker()
        {
            int rc = io_setup(depth, &ctx);
            if (rc < 0) throw std::system_error(-rc, std::generic_category(), "recovery io_setup");
            for (unsigned i = 0; i < depth; ++i) free[i] = i;
        }
        // io_destroy waits for outstanding direct I/O before the buffers are freed.
        ~Worker() { io_destroy(ctx); }
        Read& prepare(int fd, uint64_t offset, unsigned slot, int member, unsigned source_offset = 0)
        {
            unsigned i = free[--available];
            auto& r = reads[i];
            r.batch = batch;
            r.slot = slot;
            r.member = member;
            r.member_offset = source_offset;
            io_prep_pread(&r.cb, fd, buffers[i].data, page_size, offset);
            r.cb.data = &r;
            return r;
        }
        void submit(iocb **requests, unsigned count)
        {
            for (unsigned sent = 0; sent < count;) {
                int rc = io_submit(ctx, count - sent, requests + sent);
                if (rc == -EINTR) continue;
                if (rc <= 0) {
                    for (unsigned j = sent; j < count; ++j)
                        free[available++] = static_cast<Read*>(requests[j]->data) - reads.data();
                    throw std::system_error(rc ? -rc : EIO, std::generic_category(), "recovery io_submit");
                }
                sent += rc;
            }
        }
    };

    uint64_t retired_extra = 0, retired_recovered = 0;
    std::mutex workers_mu;
    std::map<IOContext, std::unique_ptr<Worker>> workers;
    Worker& worker(IOContext ctx) {
        std::lock_guard<std::mutex> lock(workers_mu);
        auto& w = workers[ctx];
        if (!w) w = std::make_unique<Worker>();
        return *w;
    }
    static struct stat info(int fd) {
        struct stat s{};
        if (fstat(fd,&s) < 0) throw std::system_error(errno, std::generic_category(), "graph stripe");
        return s;
    }
    static dev_t device(Worker& w, int fd) {
        auto it = w.devices.find(fd);
        if (it != w.devices.end()) return it->second;
        return w.devices.emplace(fd, info(fd).st_dev).first->second;
    }
    std::pair<int,uint64_t> primary(const FdAlignedRead& r) const {
        if (r.fd != even_fd) return {r.fd,r.read.offset};
        uint64_t page = r.read.offset / page_size;
        return {(page & 1) ? odd_fd : even_fd, (page >> 1) * page_size};
    }
    std::pair<int,uint64_t> alternate(dev_t src, uint64_t page) const {
        if (src != full.info.st_dev) return {full.fd, page * page_size};
        return {(page & 1) ? odd_copy.fd : even_fd, (page >> 1) * page_size};
    }

  public:
    LinuxReadRecovery(int even, int odd, const char *full_path, const char *odd_path)
        : full(full_path), odd_copy(odd_path), even_fd(even), odd_fd(odd)
    {
        auto a = info(even), b = info(odd);
        if (a.st_dev == b.st_dev || full.info.st_dev != b.st_dev || odd_copy.info.st_dev != a.st_dev ||
            full.info.st_size != a.st_size + b.st_size || odd_copy.info.st_size != b.st_size)
            throw std::invalid_argument("Recovery requires a complete graph on the odd-stripe SSD and an odd-stripe copy on the even-stripe SSD");
    }

    void release_worker(IOContext ctx) {
        std::unique_ptr<Worker> retired;
        {
            std::lock_guard<std::mutex> lock(workers_mu);
            auto it = workers.find(ctx);
            if (it == workers.end()) return;
            retired = std::move(it->second);
            workers.erase(it);
            retired_extra += retired->extra;
            retired_recovered += retired->recovered;
        }
        // Draining this context must not hold the lock other workers use.
    }

    ~LinuxReadRecovery() {
        uint64_t extra = retired_extra, recovered = retired_recovered;
        for (const auto& entry : workers) {
            extra += entry.second->extra;
            recovered += entry.second->recovered;
        }
        std::cerr << "read_recovery backup_reads=" << extra << " recovered_pages=" << recovered << std::endl;
    }

    bool read(const std::vector<FdAlignedRead>& batch, IOContext ctx, const std::function<void()>& work,
              uint64_t& extra_reads) {
        if (batch.empty() || batch.size() > max_batch) return false;
        for (const auto& r : batch) {
            if (r.read.len != page_size || r.read.offset % page_size) return false;
            if (r.fd == even_fd) continue;
            if (!r.member_ids || !r.members || r.members > max_members || !r.record_width ||
                !r.nodes_per_sector || r.nodes_per_sector > page_size / r.record_width ||
                r.members > page_size / r.record_width) return false;
        }

        auto& w = worker(ctx);
        ++w.batch;
        struct Slot { bool done = false, primary_failed = false, backup_failed = false; unsigned remaining = 0; };
        std::array<Slot,max_batch> slots{};
        std::array<iocb*,max_batch * max_members> requests{};
        std::array<dev_t,max_batch> devices{};
        unsigned left = batch.size();
        bool backups_sent = false;
        // A slow primary may complete after the next search round has started.
        // Its buffer remains owned by this worker. The generation check discards
        // late results before touching any new caller's destination.
        auto reap = [&](unsigned minimum, timespec *timeout) {
            std::array<io_event,depth> events;
            int n = io_getevents(w.ctx, minimum, depth, events.data(), timeout);
            if (n == -EINTR) return;
            if (n < 0) throw std::system_error(-n, std::generic_category(), "recovery io_getevents");
            for (int i=0; i<n; ++i) {
                auto& ev = events[i];
                auto& r = *static_cast<Read*>(ev.data);
                unsigned index = &r - w.reads.data();
                w.free[w.available++] = index;
                if (r.batch != w.batch || slots[r.slot].done) continue;
                auto& s = slots[r.slot];
                auto& target = batch[r.slot];
                char* dst = static_cast<char*>(target.read.buf);
                bool valid = ev.res == page_size && ev.res2 == 0;
                if (r.member == -1) {
                    if (valid) { std::memcpy(dst,w.buffers[index].data,page_size); s.done = true; }
                    else s.primary_failed = true;
                } else {
                    if (!valid) s.backup_failed = true;
                    else if (r.member == -2) std::memcpy(dst,w.buffers[index].data,page_size);
                    else std::memcpy(dst + r.member * target.record_width,
                                     w.buffers[index].data + r.member_offset,target.record_width);
                    if (--s.remaining == 0 && !s.backup_failed) { s.done = true; ++w.recovered; }
                }
                if (s.done) --left;
            }
            // Process the whole completion array before reporting an unrecoverable page.
            if (backups_sent)
                for (const auto& s : slots)
                    if (!s.done && s.primary_failed && s.backup_failed)
                        throw std::runtime_error("Both sources failed for a foreground read");
        };

        timespec zero{};
        if (w.available != depth) reap(0,&zero);
        while (w.available < batch.size() * (1 + max_members)) reap(1,nullptr);
        unsigned count = 0;
        for (unsigned i=0; i<batch.size(); ++i) devices[i] = device(w,primary(batch[i]).first);
        for (unsigned i=0; i<batch.size(); ++i) {
            auto [fd, offset] = primary(batch[i]);
            requests[count++] = &w.prepare(fd,offset,i,-1).cb;
        }
        const auto deadline = Clock::now() + std::chrono::microseconds(190);
        w.submit(requests.data(),count);
        if (work) work();

        while (left) {
            auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline-Clock::now()).count();
            if (remaining <= 0) { reap(0,&zero); break; }
            timespec timeout{0,static_cast<long>(remaining)};
            reap(left,&timeout);
        }
        count = 0;
        for (unsigned i=0; i<batch.size(); ++i) {
            if (slots[i].done) continue;
            auto& r = batch[i];
            if (!r.member_ids) {
                auto [fd, off] = alternate(devices[i],r.read.offset/page_size);
                requests[count++] = &w.prepare(fd,off,i,-2).cb;
                slots[i].remaining = 1;
                continue;
            }
            slots[i].remaining = r.members;
            for (unsigned j=0; j<r.members; ++j) {
                uint32_t id = r.member_ids[j];
                auto [fd,off] = alternate(devices[i],1 + uint64_t(id)/r.nodes_per_sector);
                requests[count++] = &w.prepare(fd,off,i,j,(id%r.nodes_per_sector)*r.record_width).cb;
            }
        }
        backups_sent = true;
        w.submit(requests.data(),count);
        extra_reads += count;
        w.extra += count;
        while (left) reap(1,nullptr);
        return true;
    }
};
