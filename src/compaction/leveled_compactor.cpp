#include "leveled_compactor.h"
#include "../util/fault.h"
#include <map>
#include <filesystem>
#include <sstream>
#include <iomanip>
#include <iostream>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>

#include <queue>

namespace {

// Flushes a file's contents to stable storage.
void fsyncFile(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return;
    ::fsync(fd);
    ::close(fd);
}

// Flushes a directory entry, which is what makes a rename durable.
void fsyncDir(const std::string& dir) {
    int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) return;
    ::fsync(fd);
    ::close(fd);
}

struct HeapNode {
    SSTable::Entry entry;
    size_t sst_index; // Index in sstables vector (higher = newer table)

    bool operator>(const HeapNode& other) const {
        if (entry.key != other.entry.key) {
            return entry.key > other.entry.key;
        }
        return sst_index < other.sst_index; // Higher sst_index wins
    }
};

} // namespace

std::string LeveledCompactor::makeSSTPath(int level, int counter) const {
    std::ostringstream oss;
    oss << data_dir_ << "/sst-" << level << "-" << std::setw(6) << std::setfill('0') << counter << ".sst";
    return oss.str();
}

void LeveledCompactor::run(std::vector<std::unique_ptr<SSTable>>& sstables, int& sst_counter) {
    // Count Level 0 tables
    std::vector<std::string> l0_paths;
    std::vector<std::string> l1_paths;
    
    for (const auto& sst : sstables) {
        std::string filename = std::filesystem::path(sst->path()).filename().string();
        if (filename.rfind("sst-0-", 0) == 0) {
            l0_paths.push_back(sst->path());
        } else if (filename.rfind("sst-1-", 0) == 0) {
            l1_paths.push_back(sst->path());
        }
    }

    if (l0_paths.size() < L0_THRESHOLD) {
        return; // Compaction threshold not met
    }

    std::cout << "[Compaction] Merging " << l0_paths.size() << " L0 tables with "
              << l1_paths.size() << " L1 tables...\n";

    // Sweep temporaries abandoned by an earlier interrupted compaction.
    {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(data_dir_, ec)) {
            if (entry.path().extension() == ".tmp") {
                // Best effort by design: a temporary that cannot be removed is
                // retried on the next run and is never loaded in the meantime,
                // since the engine only picks up files matching sst-N-*.sst.
                std::error_code rm_ec;
                std::filesystem::remove(entry.path(), rm_ec);
            }
        }
    }

    int l1_start = 0;
    for (const auto& p : l1_paths) {
        const std::string stem = std::filesystem::path(p).stem().string(); // sst-1-000007
        const size_t dash = stem.rfind('-');
        if (dash != std::string::npos) {
            try {
                l1_start = std::max(l1_start, std::stoi(stem.substr(dash + 1)) + 1);
            } catch (const std::exception&) {
                // Unparseable name: ignore it
            }
        }
    }

    // Number past everything on disk, not just the in-memory list: orphans from an
    // interrupted publish could otherwise collide with new names.
    {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(data_dir_, ec)) {
            const std::string stem = entry.path().stem().string();
            if (entry.path().extension() != ".sst" || stem.rfind("sst-1-", 0) != 0) continue;
            try {
                l1_start = std::max(l1_start, std::stoi(stem.substr(6)) + 1);
            } catch (const std::exception&) {}
        }
    }

    // Phase 1 - Streaming K-Way merge using Min-Heap
    std::vector<std::pair<std::string, std::string>> staged; // temporary -> final
    int l1_counter = l1_start;

    try {
        std::priority_queue<HeapNode, std::vector<HeapNode>, std::greater<HeapNode>> min_heap;
        std::vector<std::unique_ptr<SSTableIterator>> iterators;
        iterators.reserve(sstables.size());

        for (size_t i = 0; i < sstables.size(); ++i) {
            iterators.push_back(sstables[i]->createIterator());
            if (iterators[i]->hasNext()) {
                min_heap.push(HeapNode{iterators[i]->next(), i});
            }
        }

        std::vector<SSTable::Entry> current_l1_buffer;
        current_l1_buffer.reserve(L1_MAX_FILE_ENTRIES);

        auto flushBuffer = [&]() {
            if (current_l1_buffer.empty()) return;
            std::string final_path = makeSSTPath(1, l1_counter++);
            std::string tmp_path = final_path + ".tmp";
            SSTable::write(tmp_path, current_l1_buffer);
            fsyncFile(tmp_path);
            staged.emplace_back(tmp_path, final_path);
            current_l1_buffer.clear();
        };

        while (!min_heap.empty()) {
            std::string current_key = min_heap.top().entry.key;
            HeapNode winner = min_heap.top();
            min_heap.pop();

            if (iterators[winner.sst_index]->hasNext()) {
                min_heap.push(HeapNode{iterators[winner.sst_index]->next(), winner.sst_index});
            }

            // Consume older duplicates of current_key
            while (!min_heap.empty() && min_heap.top().entry.key == current_key) {
                size_t duplicate_idx = min_heap.top().sst_index;
                min_heap.pop();
                if (iterators[duplicate_idx]->hasNext()) {
                    min_heap.push(HeapNode{iterators[duplicate_idx]->next(), duplicate_idx});
                }
            }

            // Stream non-tombstone entry to L1 buffer
            if (winner.entry.value.has_value()) {
                current_l1_buffer.push_back(winner.entry);
                if (current_l1_buffer.size() >= L1_MAX_FILE_ENTRIES) {
                    flushBuffer();
                }
            }
        }

        flushBuffer();
        fault::hit("compact.after_merge");   // outputs staged as .tmp, nothing published
    } catch (...) {
        for (const auto& [tmp, fin] : staged) {
            // Also best effort, and deliberately silent: this runs during
            // unwinding, and a cleanup failure must not displace the exception
            // that actually explains what went wrong.
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
        }
        throw;
    }

    // Phase 2 - publish. Each rename is atomic, so a table is either absent or
    // present and complete.
    //
    // If anything throws part-way, undo the renames already done and drop the staged
    // temporaries; otherwise stray L1 files would shadow newer data on restart.
    // A hard crash is safe for a different reason - see DURABILITY.md.
    size_t published = 0;
    std::vector<std::unique_ptr<SSTable>> fresh;
    try {
        for (const auto& [tmp, fin] : staged) {
            std::filesystem::rename(tmp, fin);
            ++published;
            fault::hit("compact.mid_publish");
        }
        fsyncDir(data_dir_);

        // Open the replacements now, while the inputs are still on disk and the
        // compaction can still be abandoned. Opening them after the inputs are
        // removed meant an open failure left the engine with no tables at all.
        fresh.reserve(staged.size());
        for (const auto& [tmp, fin] : staged) {
            fresh.push_back(std::make_unique<SSTable>(fin));
        }
        fault::hit("compact.after_publish");   // outputs live, inputs still present
    } catch (...) {
        fresh.clear();
        std::error_code ec;
        for (size_t i = 0; i < staged.size(); ++i) {
            std::filesystem::remove(i < published ? staged[i].second : staged[i].first, ec);
        }
        throw;
    }

    // Phase 3 - only now are the inputs expendable; their contents are durable
    // under the new names.
    //
    // A failure here is reported, not thrown: the compaction has succeeded, but a
    // surviving input would be reloaded on restart and resurrect superseded keys,
    // so an operator should remove the file.
    for (const auto& sst : sstables) {
        fault::crashPoint("compact.mid_remove");
        std::error_code ec;
        std::filesystem::remove(sst->path(), ec);
        if (ec) {
            std::cerr << "[Compaction] Failed to remove compacted input " << sst->path()
                      << ": " << ec.message()
                      << ". It will be reloaded on restart and may resurrect superseded keys.\n";
        }
    }
    fsyncDir(data_dir_);
    fault::crashPoint("compact.after_remove");

    sstables = std::move(fresh);

    std::cout << "[Compaction] Compaction finished. " << staged.size() << " Level 1 tables written.\n";
    sst_counter = 0; // Reset L0 counter for subsequent flushes
}
