#include "wal.h"
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <cerrno>

std::vector<WAL::Entry> WAL::recover() const {
    // Held for the whole read, so recovery cannot race with clear() or
    // writeEntry() replacing or appending to the same file. mu_ is mutable so this
    // const method can take it.
    std::lock_guard<std::mutex> lock(mu_);

    // Recovery reads the entire WAL file into memory and parses entries.
    // Uses regular O_RDONLY (not O_DIRECT) since recovery is a one-time startup cost
    // and avoids O_DIRECT alignment constraints that complicate cross-block reads.
    int rfd = open(path_.c_str(), O_RDONLY);
    if (rfd < 0) return {};

    // Refuse a log too large to hold, rather than being killed trying. A healthy
    // log is bounded by the memtable threshold, so an oversized one means flushes
    // have been failing. Checked with fstat before any allocation.
    struct stat st;
    if (fstat(rfd, &st) == 0 && static_cast<uint64_t>(st.st_size) > MAX_RECOVERY_BYTES) {
        const off_t size = st.st_size;
        close(rfd);
        throw std::runtime_error(
            "WAL: refusing to recover " + std::to_string(size) + " byte log; the limit is " +
            std::to_string(MAX_RECOVERY_BYTES) +
            " bytes. A log this large means memtable flushes have not been "
            "clearing it — investigate flush failures before recovering.");
    }

    // Read entire file into a contiguous buffer
    std::vector<char> buf;
    char tmp[4096];
    ssize_t bytes;
    while (true) {
        bytes = read(rfd, tmp, sizeof(tmp));

        // A signal mid-read returns -1/EINTR without having failed; retry rather than
        // treating it as end of file and discarding the rest of the log.
        if (bytes < 0) {
            if (errno == EINTR) continue;

            // A real read error. Returning what we have would present a partial
            // log as a complete one, so refuse instead.
            const int err = errno;
            close(rfd);
            throw std::runtime_error(std::string("WAL: read failed during recovery: ") +
                                     std::strerror(err));
        }

        if (bytes == 0) break;   // end of file

        // Backstop for the fstat check above: a log being appended to while
        // recovery reads it can outgrow the size reported at open, and fstat
        // can fail outright on an unusual filesystem.
        if (buf.size() + static_cast<size_t>(bytes) > MAX_RECOVERY_BYTES) {
            close(rfd);
            throw std::runtime_error(
                "WAL: log exceeded the " + std::to_string(MAX_RECOVERY_BYTES) +
                " byte recovery limit while being read");
        }

        buf.insert(buf.end(), tmp, tmp + bytes);
    }
    close(rfd);

    std::vector<Entry> entries;
    size_t offset = 0;
    size_t total = buf.size();

    while (offset < total) {
        // Each WAL entry is written as a 512-byte-aligned block (for O_DIRECT).
        // Record the start so we can skip padding after reading the entry.
        size_t entry_start = offset;

        if (offset + 1 > total) break;
        uint8_t type = static_cast<uint8_t>(buf[offset++]);
        if (type == 0) {
            // Hit padding — skip to next 512-byte boundary
            offset = ((entry_start / 512) + 1) * 512;
            continue;
        }

        // A truncated or corrupted length header is skipped, not fatal. Entries are
        // 512-byte aligned, so advancing to the next boundary resynchronises with the
        // record stream (as the padding and CRC-mismatch cases do) and always moves
        // forward.
        if (offset + 8 > total) {
            offset = ((entry_start / 512) + 1) * 512;
            continue;
        }

        uint32_t klen, vlen;
        std::memcpy(&klen, buf.data() + offset, 4); offset += 4;
        std::memcpy(&vlen, buf.data() + offset, 4); offset += 4;

        if (offset + klen + vlen + 4 > total) {
            std::cerr << "WAL: entry at offset " << entry_start
                      << " declares a length past the end of the log (klen=" << klen
                      << ", vlen=" << vlen << "). Skipping corrupted entry.\n";
            offset = ((entry_start / 512) + 1) * 512;
            continue;
        }

        std::string key(buf.data() + offset, klen); offset += klen;
        std::string value(buf.data() + offset, vlen); offset += vlen;

        uint32_t stored_crc;
        std::memcpy(&stored_crc, buf.data() + offset, 4); offset += 4;

        // Validate CRC before accepting the entry
        uint32_t expected_crc = crc32(type, key, value);
        if (stored_crc != expected_crc) {
            std::cerr << "WAL: CRC mismatch for key '" << key
                      << "' (stored=0x" << std::hex << stored_crc
                      << ", expected=0x" << expected_crc << std::dec
                      << "). Skipping corrupted entry.\n";
            // Skip to next aligned boundary
            offset = ((entry_start / 512) + 1) * 512;
            continue;
        }

        Entry e;
        // Only the two defined type bytes are accepted. An unrecognised type that passes
        // CRC is skipped like a CRC mismatch, rather than becoming a deletion.
        if (type != 0x01 && type != 0x02) {
            std::cerr << "WAL: entry at offset " << entry_start
                      << " has unrecognised type byte 0x" << std::hex
                      << static_cast<int>(type) << std::dec
                      << "; skipping rather than treating it as a delete.\n";
            offset = ((entry_start / 512) + 1) * 512;
            continue;
        }

        e.type = (type == 0x01) ? Entry::Type::PUT : Entry::Type::DEL;
        e.key = key;
        e.value = value;
        entries.push_back(std::move(e));

        // Advance to next 512-byte boundary (skip O_DIRECT padding)
        size_t entry_size = 1 + 4 + 4 + klen + vlen + 4;
        size_t aligned_size = (entry_size + 511) & ~511;
        offset = entry_start + aligned_size;
    }
    return entries;
}
