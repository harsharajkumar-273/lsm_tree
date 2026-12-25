#pragma once
#include "../memtable/skip_list.h"
#include "../wal/wal.h"
#include "../sstable/sstable.h"
#include "../compaction/leveled_compactor.h"
#include <string>
#include <vector>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <limits>
#include <utility>

class LSMEngine {
public:
    explicit LSMEngine(const std::string& data_dir,
                       size_t memtable_max_bytes = Memtable::DEFAULT_MAX_BYTES,
                       WAL::Durability durability = WAL::Durability::Async);
    ~LSMEngine();

    // Returns by value: a reference to the parameter would dangle if a caller
    // passed a temporary.
    static std::string ensureDir(const std::string& dir);

    void put(const std::string& key, const std::string& value);
    void del(const std::string& key);
    std::optional<std::string> get(const std::string& key) const;

    // Live key/value pairs with start <= key < end, in key order, at most
    // `limit` of them. No `end` means no upper bound.
    //
    // Merges the memtable and every overlapping SSTable using get()'s precedence, so
    // a scan and a point read never disagree. The shared lock is held for the whole
    // merge, giving a consistent view.
    using KV = std::pair<std::string, std::string>;
    std::vector<KV> scan(const std::string& start,
                         const std::optional<std::string>& end = std::nullopt,
                         size_t limit = std::numeric_limits<size_t>::max()) const;

    void flush();

    // Durability barrier: when this returns, every put()/del() that returned
    // before the call is on stable storage (WAL fdatasynced, or already in an
    // fsynced SSTable). In Durable mode every put()/del() already implies this.
    void sync();
    uint64_t walSyncCount() const { return wal_.syncCount(); }

    size_t memtableSize()  const {
        std::shared_lock<std::shared_mutex> lock(mu_);
        return memtable_->size();
    }
    size_t sstableCount()  const {
        std::shared_lock<std::shared_mutex> lock(mu_);
        return sstables_.size();
    }

private:
    // Guards every member below it.
    //
    // Shared rather than exclusive because reads are the common case and are
    // parallel-safe: Memtable::get() is const and SSTable::get() opens its own
    // ifstream per call.
    mutable std::shared_mutex mu_;

    std::string data_dir_;
    size_t memtable_max_bytes_;

    // Declared - and so acquired - before wal_, because members initialise in
    // declaration order and wal_ creates the log. This way a process that loses the
    // lock never touches wal.log.
    int lock_fd_ = -1;

    WAL         wal_;
    std::unique_ptr<Memtable> memtable_;
    std::vector<std::unique_ptr<SSTable>> sstables_;
    int sst_counter_ = 0;
    LeveledCompactor compactor_;

    // Requires the caller to already hold mu_ exclusively. Called from put(),
    // del() and flush(), all of which take that lock — taking it again here
    // would deadlock, since std::shared_mutex is not recursive.
    static int acquireDirectoryLock(const std::string& dir);

    void flushMemtable();
    void recoverFromWAL();
    void loadSSTables();
    std::string sstPath(int level, int counter) const;
};
