#include "wal.h"
#include "../util/fault.h"
#include <stdexcept>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <cstring>
#include <limits>
#include <iostream>
#include <filesystem>
#include <algorithm>
#include <cerrno>

WAL::WAL(const std::string& path, Durability durability) : path_(path), durability_(durability) {
    // No O_APPEND: with an explicit offset on every write it would override that
    // offset and bring back the completion-order dependency.
    fd_ = open(path.c_str(), O_WRONLY | O_CREAT | O_DIRECT, 0644);
    if (fd_ < 0) throw std::runtime_error("WAL: cannot open file with O_DIRECT: " + path);

    // Resume at the end of an existing log rather than at zero, so reopening a
    // WAL appends to it instead of overwriting from the start.
    struct stat st;
    if (fstat(fd_, &st) != 0) {
        close(fd_);
        fd_ = -1;
        throw std::runtime_error("WAL: cannot stat log to establish write offset: " + path);
    }
    write_offset_ = static_cast<uint64_t>(st.st_size);

    if (io_uring_queue_init(8, &ring_, 0) < 0) {
        close(fd_);
        fd_ = -1;
        throw std::runtime_error("WAL: failed to init io_uring");
    }
    ring_ready_ = true;
}

WAL::~WAL() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        drain();
    }
    // Ensure all writes are durable on disk before closing.
    if (fd_ >= 0) fdatasync(fd_);
    if (ring_ready_) {
        io_uring_queue_exit(&ring_);
        ring_ready_ = false;
    }
    if (fd_ >= 0) close(fd_);
}

WAL::Ticket WAL::appendPut(const std::string& key, const std::string& value) {
    return writeEntry(Entry::Type::PUT, key, value);
}

WAL::Ticket WAL::appendDel(const std::string& key) {
    return writeEntry(Entry::Type::DEL, key, "");
}

void WAL::logPut(const std::string& key, const std::string& value) {
    Ticket t = appendPut(key, value);
    if (durability_ == Durability::Durable) waitDurable(t);
}

void WAL::logDel(const std::string& key) {
    Ticket t = appendDel(key);
    if (durability_ == Durability::Durable) waitDurable(t);
}

void WAL::sync() {
    Ticket t;
    {
        std::lock_guard<std::mutex> lock(mu_);
        t.end = write_offset_;
        t.epoch = epoch_.load();
    }
    waitDurable(t);
}

// Group commit. The first waiter that finds no sync running becomes the leader:
// it drains completions (so every write submitted so far has actually landed),
// notes how far the log extends, and runs one fdatasync covering all of it.
// Waiters whose record is within that range return without syncing again.
void WAL::waitDurable(Ticket t) {
    std::unique_lock<std::mutex> lock(sync_mu_);
    while (true) {
        if (t.epoch != epoch_.load()) return;    // flushed to an SSTable since
        if (durable_end_ >= t.end) return;
        if (sync_in_progress_) {
            sync_cv_.wait(lock);
            continue;
        }

        sync_in_progress_ = true;
        const uint64_t epoch = epoch_.load();
        lock.unlock();

        uint64_t target = 0;
        std::string error;
        try {
            int fd;
            {
                std::lock_guard<std::mutex> g(mu_);
                drain();
                if (!failure_.empty()) error = failure_;
                target = write_offset_;
                fd = fd_;
            }
            if (error.empty()) {
                fault::hit("wal.before_fdatasync");
                // clear() waits for sync_in_progress_ to drop before it closes
                // fd_, so the descriptor stays valid for the whole call.
                sync_calls_.fetch_add(1);
                if (fault::shouldFail("wal.fdatasync_error") || ::fdatasync(fd) != 0) {
                    error = std::string("fdatasync failed: ") + std::strerror(errno);
                }
                if (error.empty()) fault::hit("wal.after_fdatasync");
            }
        } catch (...) {
            lock.lock();
            sync_in_progress_ = false;
            sync_cv_.notify_all();
            throw;
        }

        lock.lock();
        sync_in_progress_ = false;
        if (error.empty() && epoch_.load() == epoch) durable_end_ = std::max(durable_end_, target);
        sync_cv_.notify_all();
        if (!error.empty()) throw std::runtime_error("WAL: " + error);
    }
}

void WAL::clear() {
    // Wait out any group-commit leader: it is using fd_ without holding mu_.
    // Holding sync_mu_ for the rest of the call also stops a new leader starting.
    std::unique_lock<std::mutex> sync_lock(sync_mu_);
    sync_cv_.wait(sync_lock, [&] { return !sync_in_progress_; });
    durable_end_ = 0;

    std::lock_guard<std::mutex> lock(mu_);
    epoch_.fetch_add(1);
    sync_cv_.notify_all();
    drain();                     // drain all pending in-flight CQEs synchronously

    // Handles are marked released as they are released, and removal uses the
    // non-throwing overload, so a failed removal cannot leave the destructor
    // exiting the ring or closing the descriptor a second time.
    if (ring_ready_) {
        io_uring_queue_exit(&ring_);
        ring_ready_ = false;
    }
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }

    std::error_code ec;
    std::filesystem::remove(path_, ec);
    if (ec) {
        throw std::runtime_error("WAL: failed to remove log during clear: " + ec.message());
    }

    fd_ = open(path_.c_str(), O_WRONLY | O_CREAT | O_DIRECT, 0644);
    if (fd_ < 0) {
        throw std::runtime_error("WAL: cannot reopen log after clear: " + path_);
    }

    // The file was just removed and recreated, so the next record goes to 0.
    // Missing this would leave writes landing past a hole the size of the old log.
    write_offset_ = 0;

    if (io_uring_queue_init(8, &ring_, 0) < 0) {
        close(fd_);
        fd_ = -1;
        throw std::runtime_error("WAL: failed to re-init io_uring after clear");
    }
    ring_ready_ = true;
    pending_cqes_ = 0;

    // The log that failed no longer exists: clear() only runs once its entries are
    // durable in an SSTable. Keeping failure_ would make the engine refuse every
    // write forever after one transient error.
    failure_.clear();
}

WAL::Ticket WAL::writeEntry(Entry::Type type, const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lock(mu_);

    // A completion has already reported a failed or short write, so the log has a
    // hole. Refuse further entries rather than appending after it.
    if (!failure_.empty()) {
        throw std::runtime_error("WAL: refusing to write, " + failure_);
    }
    // Lengths are stored as uint32_t on disk, so anything that will not fit is
    // refused rather than silently truncated, which would corrupt the log from
    // that record onward.
    constexpr size_t kMaxFieldBytes = std::numeric_limits<uint32_t>::max();
    if (key.size() > kMaxFieldBytes || value.size() > kMaxFieldBytes) {
        throw std::length_error(
            "WAL: key or value exceeds the 4 GiB limit imposed by the on-disk "
            "length field (key=" + std::to_string(key.size()) +
            ", value=" + std::to_string(value.size()) + ")");
    }

    fault::hit("wal.before_append");

    // Allocate 4096-aligned buffer for O_DIRECT
    size_t size = 1 + 4 + 4 + key.size() + value.size() + 4;
    size_t aligned_size = (size + 511) & ~511; // Align to 512 for O_DIRECT
    
    void* buf;
    if (posix_memalign(&buf, 4096, aligned_size) != 0) throw std::runtime_error("WAL: memalign failed");
    std::memset(buf, 0, aligned_size);

    char* p = static_cast<char*>(buf);
    *p++ = static_cast<uint8_t>(type);
    // Explicit casts: the bounds above guarantee these fit, and stating the
    // conversion stops a future reader wondering whether it was intended.
    uint32_t klen = static_cast<uint32_t>(key.size());
    uint32_t vlen = static_cast<uint32_t>(value.size());
    std::memcpy(p, &klen, 4); p += 4;
    std::memcpy(p, &vlen, 4); p += 4;
    std::memcpy(p, key.data(), klen); p += klen;
    std::memcpy(p, value.data(), vlen); p += vlen;
    
    uint32_t crc = crc32(static_cast<uint8_t>(type), key, value);
    std::memcpy(p, &crc, 4);

    // Prepare io_uring SQE. io_uring_get_sqe() returns nullptr when the submission
    // ring is full, so the result must be checked.
    struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
    if (!sqe) {
        // Flush what is queued to release slots, harvest completions, retry once.
        int flushed = io_uring_submit(&ring_);
        if (flushed < 0) {
            free(buf);
            throw std::runtime_error(std::string("WAL: io_uring_submit failed while draining: ")
                                     + std::strerror(-flushed));
        }
        if (flushed > 0) {
            pending_cqes_ += static_cast<size_t>(flushed);
        }
        reap();
        sqe = io_uring_get_sqe(&ring_);
        if (!sqe) {
            free(buf);
            throw std::runtime_error("WAL: io_uring submission queue full");
        }
    }

    // Carry the requested length alongside the buffer so the completion can be
    // compared against it. The offset is taken and advanced while mu_ is held, so
    // two writers are never handed the same position.
    const uint64_t offset = write_offset_;
    write_offset_ += aligned_size;

    auto* pending = new PendingWrite{ buf, aligned_size, offset, 1 };

    io_uring_prep_write(sqe, fd_, buf, aligned_size, offset);
    io_uring_sqe_set_data(sqe, pending);
    
    // io_uring_submit() returns a negative errno on failure. It must be checked:
    // a failed submission produces no completion, so the buffer would leak and the
    // SQE would keep occupying one of the ring's slots.
    int submitted = io_uring_submit(&ring_);
    if (submitted < 0) {
        // Detach the buffer from the completion tag, but deliberately do not free it.
        // A failed submit may leave the SQE queued with sqe->addr still pointing here,
        // and a later submit could make the kernel read freed memory. The buffer is
        // therefore retained for the lifetime of the ring - an intentional leak.
        io_uring_sqe_set_data(sqe, nullptr);
        // `pending` is retained for the same reason as the buffer it describes.
        throw std::runtime_error(std::string("WAL: io_uring_submit failed: ")
                                 + std::strerror(-submitted));
    }
    if (submitted > 0) {
        pending_cqes_ += static_cast<size_t>(submitted);
    }

    // Reap any completed CQEs (non-blocking) to free buffers promptly
    reap();

    // epoch_ only changes inside clear() while mu_ is held, so this offset and
    // epoch describe the same log.
    Ticket ticket;
    ticket.end = write_offset_;
    ticket.epoch = epoch_.load();
    fault::hit("wal.after_append");
    return ticket;
}

void WAL::recordFailure(const std::string& detail) {
    // Keep the first failure: it is the one that explains where the log stopped
    // being trustworthy. Later ones are usually consequences of it.
    if (failure_.empty()) {
        failure_ = detail;
    }
    std::cerr << "[WAL] " << detail << std::endl;
}

int WAL::resubmit(PendingWrite* p) {
    struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
    if (!sqe) return 0;   // nothing queued, so the caller still owns the buffer
    ++p->attempts;
    io_uring_prep_write(sqe, fd_, p->buf, p->bytes, p->offset);
    io_uring_sqe_set_data(sqe, p);
    const int submitted = io_uring_submit(&ring_);
    if (submitted < 0) {
        // As in writeEntry(): a failed submit may leave the SQE queued with its
        // address pointing at the buffer, so the buffer must not be freed. Leak it
        // (and `p`) and detach the tag so reap() cannot touch either again.
        io_uring_sqe_set_data(sqe, nullptr);
        recordFailure(std::string("resubmitting cancelled write failed: ") + std::strerror(-submitted) +
                      " (offset " + std::to_string(p->offset) + ")");
        return -1;
    }
    return 1;
}

void WAL::reap() {
    struct io_uring_cqe* cqe;
    while (io_uring_peek_cqe(&ring_, &cqe) == 0) {
        auto* pending = static_cast<PendingWrite*>(io_uring_cqe_get_data(cqe));

        // cqe->res carries the write's outcome. A negative value means nothing reached
        // the log; a value below the requested length means the record is truncated.
        if (pending) {
            int32_t res = cqe->res;
            if (fault::shouldFail("wal.cqe_error")) res = -EIO;
            if (fault::shouldFail("wal.short_write")) res = static_cast<int32_t>(pending->bytes / 2);
            if (fault::shouldFail("wal.cqe_cancel")) res = -ECANCELED;

            // -ECANCELED means the kernel abandoned the request (typically the submitting
            // thread exited), not that the write failed. The record stays pending and is
            // resubmitted at the same offset; rewriting is idempotent.
            if (res == -ECANCELED) {
                if (pending->attempts < kMaxWriteAttempts) {
                    const int r = resubmit(pending);
                    cancel_retries_.fetch_add(1);
                    if (r == 1) {
                        io_uring_cqe_seen(&ring_, cqe);
                        continue;   // pending_cqes_ unchanged: one in flight before, one after
                    }
                    if (r < 0) {    // failure already recorded; buffer deliberately retained
                        io_uring_cqe_seen(&ring_, cqe);
                        if (pending_cqes_ > 0) --pending_cqes_;
                        continue;
                    }
                }
                recordFailure("write cancelled " + std::to_string(pending->attempts) +
                              " time(s) and could not be completed (offset " +
                              std::to_string(pending->offset) + ")");
            } else if (res < 0) {
                recordFailure(std::string("write failed: ") + std::strerror(-res));
            } else if (static_cast<size_t>(res) < pending->bytes) {
                recordFailure("short write: " + std::to_string(res) + " of "
                              + std::to_string(pending->bytes) + " bytes reached the log");
            }

            free(pending->buf);
            delete pending;
        }

        io_uring_cqe_seen(&ring_, cqe);
        if (pending_cqes_ > 0) {
            --pending_cqes_;
        }
    }
}

void WAL::drain() {
    reap();
    while (pending_cqes_ > 0 && ring_ready_) {
        struct __kernel_timespec ts;
        ts.tv_sec = 5;
        ts.tv_nsec = 0;

        struct io_uring_cqe* cqe = nullptr;
        int ret = io_uring_wait_cqe_timeout(&ring_, &cqe, &ts);

        if (ret == -EINTR) {
            continue;
        }

        if (ret < 0) {
            recordFailure("drain wait failed or timed out: " + std::string(std::strerror(-ret)));
            break;
        }

        reap();
    }
}

uint32_t WAL::crc32(uint8_t type, const std::string& key, const std::string& value) {
    uint32_t crc = 0xFFFFFFFF;
    auto update = [&](uint8_t byte) {
        crc ^= byte;
        for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0xEDB88320 & -(crc & 1));
    };
    update(type);
    for (unsigned char c : key) update(c);
    for (unsigned char c : value) update(c);
    return crc ^ 0xFFFFFFFF;
}
