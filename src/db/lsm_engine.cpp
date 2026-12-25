#include "lsm_engine.h"
#include "../util/fault.h"
#include <filesystem>
#include <limits>
#include <algorithm>
#include <stdexcept>
#include <sstream>
#include <iomanip>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <iostream>
#include <queue>

struct SSTFile {
    std::filesystem::path path;
    int level;
    int counter;
};

LSMEngine::LSMEngine(const std::string& data_dir, size_t memtable_max_bytes, WAL::Durability durability)
    : data_dir_(data_dir)
    , memtable_max_bytes_(memtable_max_bytes)
    , lock_fd_(acquireDirectoryLock(ensureDir(data_dir)))
    , wal_(data_dir + "/wal.log", durability)
    , memtable_(std::make_unique<Memtable>(memtable_max_bytes))
    , compactor_(data_dir)
{
    recoverFromWAL();
    loadSSTables();
}

LSMEngine::~LSMEngine() {
    // Persist whatever remains in the memtable before going away.
    //
    // Failures are reported and swallowed: a destructor that throws during stack
    // unwinding terminates the process.
    try {
        flush();
    } catch (const std::exception& e) {
        std::cerr << "[LSMEngine] flush during shutdown failed: " << e.what() << std::endl;
    } catch (...) {
        std::cerr << "[LSMEngine] flush during shutdown failed" << std::endl;
    }

    if (lock_fd_ >= 0) {
        flock(lock_fd_, LOCK_UN);
        close(lock_fd_);
    }
}

int LSMEngine::acquireDirectoryLock(const std::string& dir) {
    // Called from the initialiser list so it completes before wal_ is built,
    // which is what stops a second process creating or appending to wal.log
    // while it is still waiting to be refused the lock.
    int fd = open((dir + "/LOCK").c_str(), O_CREAT | O_RDWR, 0644);
    if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (fd >= 0) close(fd);
        throw std::runtime_error("LSMEngine: failed to acquire lock on " + dir);
    }
    return fd;
}

std::string LSMEngine::ensureDir(const std::string& dir) {
    std::filesystem::create_directories(dir);
    return dir;
}

// In Durable mode the wait for fdatasync happens *after* mu_ is released, so
// concurrent writers can share one fdatasync (group commit).
void LSMEngine::put(const std::string& key, const std::string& value) {
    WAL::Ticket ticket;
    {
        std::unique_lock<std::shared_mutex> lock(mu_);
        ticket = wal_.appendPut(key, value);
        memtable_->put(key, value);
        if (memtable_->isFull()) {
            flushMemtable();
        }
    }
    if (wal_.durability() == WAL::Durability::Durable) wal_.waitDurable(ticket);
}

void LSMEngine::del(const std::string& key) {
    WAL::Ticket ticket;
    {
        std::unique_lock<std::shared_mutex> lock(mu_);
        ticket = wal_.appendDel(key);
        memtable_->del(key);
        if (memtable_->isFull()) {
            flushMemtable();
        }
    }
    if (wal_.durability() == WAL::Durability::Durable) wal_.waitDurable(ticket);
}

void LSMEngine::sync() {
    wal_.sync();
}

std::optional<std::string> LSMEngine::get(const std::string& key) const {
    std::shared_lock<std::shared_mutex> lock(mu_);

    // 1. Search in MemTable
    auto mem_result = memtable_->get(key);
    if (mem_result.has_value()) {
        return mem_result.value();
    }

    // 2. Search in SSTables (newest to oldest: from back of vector to front)
    for (int i = static_cast<int>(sstables_.size()) - 1; i >= 0; --i) {
        auto sst_result = sstables_[i]->get(key);
        if (sst_result.has_value()) {
            return sst_result.value();
        }
    }
    return std::nullopt;
}

namespace {

// One sorted input to a range scan: the memtable or a single SSTable.
// `rank` orders sources by precedence (lower is newer), matching the order get()
// consults them, so a scan resolves duplicate keys like a point read.
class ScanSource {
public:
    explicit ScanSource(size_t rank) : rank_(rank) {}
    virtual ~ScanSource() = default;

    virtual bool valid() const = 0;
    virtual const std::string& key() const = 0;
    virtual const std::optional<std::string>& value() const = 0;
    virtual void next() = 0;

    size_t rank() const { return rank_; }

private:
    size_t rank_;
};

class MemtableSource final : public ScanSource {
public:
    MemtableSource(const Memtable& m, const std::string& start, size_t rank)
        : ScanSource(rank), it_(m.seek(start)), end_(m.end()) {}

    bool valid() const override { return it_ != end_; }
    const std::string& key() const override { return it_->first; }
    const std::optional<std::string>& value() const override { return it_->second; }
    void next() override { ++it_; }

private:
    Memtable::Iterator it_;
    Memtable::Iterator end_;
};

class SSTableSource final : public ScanSource {
public:
    SSTableSource(const SSTable& t, const std::string& start, size_t rank)
        : ScanSource(rank), it_(t.createIterator(start)) { next(); }

    // SSTableIterator hands entries out by value, so the current one is held
    // here and key()/value() can return references like the memtable side.
    bool valid() const override { return cur_.has_value(); }
    const std::string& key() const override { return cur_->key; }
    const std::optional<std::string>& value() const override { return cur_->value; }
    void next() override {
        if (it_->hasNext()) cur_ = it_->next();
        else cur_.reset();
    }

private:
    std::unique_ptr<SSTableIterator> it_;
    std::optional<SSTable::Entry> cur_;
};

}  // namespace

std::vector<LSMEngine::KV> LSMEngine::scan(const std::string& start,
                                           const std::optional<std::string>& end,
                                           size_t limit) const {
    std::vector<KV> out;
    if (limit == 0 || (end && *end <= start)) return out;

    std::shared_lock<std::shared_mutex> lock(mu_);

    std::vector<std::unique_ptr<ScanSource>> sources;
    sources.push_back(std::make_unique<MemtableSource>(*memtable_, start, 0));
    for (size_t i = sstables_.size(); i-- > 0;) {
        const SSTable& t = *sstables_[i];
        // Skip tables that cannot hold anything in range. smallestKey() and
        // largestKey() are taken from the index, so an empty table has no
        // meaningful bounds and is skipped outright.
        if (t.indexSize() == 0) continue;
        if (t.largestKey() < start) continue;
        if (end && !(t.smallestKey() < *end)) continue;
        sources.push_back(std::make_unique<SSTableSource>(t, start, sources.size()));
    }

    // Min-heap on (key, rank): the top is the smallest key, and among equal
    // keys the newest source.
    auto later = [](const ScanSource* a, const ScanSource* b) {
        if (a->key() != b->key()) return a->key() > b->key();
        return a->rank() > b->rank();
    };
    std::priority_queue<ScanSource*, std::vector<ScanSource*>, decltype(later)> heap(later);
    for (auto& s : sources) {
        if (s->valid()) heap.push(s.get());
    }

    while (!heap.empty() && out.size() < limit) {
        ScanSource* winner = heap.top();
        heap.pop();
        if (end && !(winner->key() < *end)) break;

        // Copied before any source advances: the older duplicates popped
        // below share this key, and the winner itself moves on afterwards.
        std::string key = winner->key();
        std::optional<std::string> value = winner->value();

        // Every older version of this key is shadowed. Advance past them.
        while (!heap.empty() && heap.top()->key() == key) {
            ScanSource* stale = heap.top();
            heap.pop();
            stale->next();
            if (stale->valid()) heap.push(stale);
        }
        winner->next();
        if (winner->valid()) heap.push(winner);

        if (value) out.emplace_back(std::move(key), std::move(*value));
    }
    return out;
}

void LSMEngine::flush() {
    std::unique_lock<std::shared_mutex> lock(mu_);
    if (!memtable_->empty()) {
        flushMemtable();
    }
}

void LSMEngine::flushMemtable() {
    if (memtable_->empty()) return;

    std::vector<SSTable::Entry> entries;
    entries.reserve(memtable_->size());
    for (auto it = memtable_->begin(); it != memtable_->end(); ++it) {
        entries.push_back({it->first, it->second});
    }

    // Level 0 files get sst-0-xxxxxx.sst path
    fault::hit("flush.before_sst");
    std::string path = sstPath(0, sst_counter_++);
    SSTable::write(path, entries);
    sstables_.push_back(std::make_unique<SSTable>(path));
    fault::hit("flush.after_sst");   // table durable, WAL still holds the same entries

    // Build the replacement memtable before discarding the log, so a failed
    // allocation cannot leave entries in RAM with no log behind them.
    auto replacement = std::make_unique<Memtable>(memtable_max_bytes_);
    wal_.clear();
    memtable_ = std::move(replacement);
    fault::hit("flush.after_wal_clear");

    // Run leveled compaction if necessary
    compactor_.run(sstables_, sst_counter_);
}

void LSMEngine::recoverFromWAL() {
    auto entries = wal_.recover();
    for (auto& e : entries) {
        if (e.type == WAL::Entry::Type::PUT)
            memtable_->put(e.key, e.value);
        else
            memtable_->del(e.key);
    }
}

void LSMEngine::loadSSTables() {
    std::vector<SSTFile> sst_files;
    for (auto& entry : std::filesystem::directory_iterator(data_dir_)) {
        if (entry.path().extension() == ".sst") {
            // Parse sst-<level>-<counter> by locating the separator, not by fixed offsets:
            // the level is unpadded and the counter is padded to a *minimum* of six digits,
            // so fixed offsets silently misparse e.g. sst-10-000000.sst as level 1.
            // These values decide which table shadows which, so they must be exact.
            const std::string stem = entry.path().stem().string();
            if (stem.rfind("sst-", 0) != 0) continue;

            const size_t sep = stem.find('-', 4);
            if (sep == std::string::npos) continue;

            const std::string level_str   = stem.substr(4, sep - 4);
            const std::string counter_str = stem.substr(sep + 1);

            auto allDigits = [](const std::string& v) {
                return !v.empty() && v.find_first_not_of("0123456789") == std::string::npos;
            };

            if (!allDigits(level_str) || !allDigits(counter_str)) {
                std::cerr << "[LSMEngine] skipping SSTable with unparseable name: "
                          << stem << ".sst" << std::endl;
                continue;
            }

            try {
                // Parsed as long long so a value beyond int range is reported
                // rather than wrapping into a plausible-looking sort key.
                const long long level   = std::stoll(level_str);
                const long long counter = std::stoll(counter_str);
                if (level > std::numeric_limits<int>::max() || counter > std::numeric_limits<int>::max()) {
                    std::cerr << "[LSMEngine] skipping SSTable with out-of-range name: "
                              << stem << ".sst" << std::endl;
                    continue;
                }
                sst_files.push_back({entry.path(), static_cast<int>(level), static_cast<int>(counter)});
            } catch (const std::exception& e) {
                std::cerr << "[LSMEngine] skipping SSTable " << stem << ".sst: "
                          << e.what() << std::endl;
            }
        }
    }

    // Sort: Level 1 comes BEFORE Level 0; within levels sort by counter ascending.
    std::sort(sst_files.begin(), sst_files.end(), [](const SSTFile& a, const SSTFile& b) {
        if (a.level != b.level) {
            return a.level > b.level;
        }
        return a.counter < b.counter;
    });

    for (auto& f : sst_files) {
        sstables_.push_back(std::make_unique<SSTable>(f.path.string()));
        if (f.level == 0) {
            sst_counter_ = std::max(sst_counter_, f.counter + 1);
        }
    }
}

std::string LSMEngine::sstPath(int level, int counter) const {
    std::ostringstream oss;
    oss << data_dir_ << "/sst-" << level << "-" << std::setw(6) << std::setfill('0') << counter << ".sst";
    return oss.str();
}
