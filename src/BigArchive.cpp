// =============================================================================
// hwrm-big - .big archive reader
// =============================================================================
// A 64-bit reader for the shipped archive format. The on-disk
// layout is unchanged; all positions and sizes are computed in 64-bit and all
// packed on-disk fields are read byte-wise so no unaligned pointer or struct
// cast is ever dereferenced.
// =============================================================================

#include "hwrm_big/VFS.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <zlib.h>

namespace hwrm::vfs {
namespace {

constexpr std::uint64_t kHeaderSize = 0xb4;
constexpr std::uint64_t kRootHeaderSize = 0x18;
constexpr std::uint64_t kTocEntrySize = 0x8a;
constexpr std::uint64_t kFolderEntrySize = 0x0c;
constexpr std::uint64_t kFileEntrySize = 0x11;
constexpr std::uint32_t kArchiveVersion = 2;
constexpr std::uint32_t kKeyBlockMagic = 0xdeadbe7a;
constexpr std::uint32_t kMaxKeySize = 0x400;
constexpr char kArchiveSignature[8] = {'_', 'A', 'R', 'C', 'H', 'I', 'V', 'E'};
constexpr char kArchiveRootKey[] = "DFC9AF62-FC1B-4180-BC27-11CCE87D3EFF";

std::uint16_t readLE16(std::uint8_t const* p) {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                      (static_cast<std::uint16_t>(p[1]) << 8));
}

std::uint32_t readLE32(std::uint8_t const* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

void setError(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

bool fits(std::uint64_t limit, std::uint64_t offset, std::uint64_t count,
          std::uint64_t stride, std::uint64_t* end = nullptr) {
    if (stride != 0 && count > (std::numeric_limits<std::uint64_t>::max() / stride)) {
        return false;
    }
    std::uint64_t const bytes = count * stride;
    if (offset > limit || bytes > limit - offset) {
        return false;
    }
    if (end != nullptr) {
        *end = offset + bytes;
    }
    return true;
}

std::string cStringAt(std::uint8_t const* root, std::uint64_t rootSize,
                      std::uint64_t stringOffset, std::uint32_t offset) {
    if (stringOffset >= rootSize || offset >= rootSize - stringOffset) {
        return {};
    }
    std::uint64_t const begin = stringOffset + offset;
    std::uint64_t const available = rootSize - begin;
    char const* text = reinterpret_cast<char const*>(root + begin);
    std::size_t const length = strnlen(text, static_cast<std::size_t>(available));
    return std::string(text, length);
}

std::string normalizeOrEmpty(std::string_view value) {
    auto normalized = NormalizePath(value);
    return normalized ? *normalized : std::string{};
}

// ---------------------------------------------------------------------------
// MD5 (file integrity only). Retail: FileIO/MD5.cpp.
// ---------------------------------------------------------------------------

class Md5 {
public:
    Md5() { reset(); }

    void update(void const* data, std::size_t size) {
        auto const* bytes = static_cast<std::uint8_t const*>(data);
        count_ += size;
        while (size != 0) {
            std::size_t const take = std::min<std::size_t>(size, 64 - used_);
            std::memcpy(buffer_ + used_, bytes, take);
            used_ += take;
            bytes += take;
            size -= take;
            if (used_ == 64) {
                transform(buffer_);
                used_ = 0;
            }
        }
    }

    void final(std::uint8_t out[16]) {
        std::uint64_t const bitCount = count_ * 8;
        std::uint8_t pad[72] = {0x80};
        std::size_t const padSize = (used_ < 56) ? (56 - used_) : (120 - used_);
        update(pad, padSize);
        std::uint8_t length[8];
        for (int i = 0; i < 8; ++i) {
            length[i] = static_cast<std::uint8_t>(bitCount >> (8 * i));
        }
        update(length, 8);
        for (int i = 0; i < 4; ++i) {
            for (int b = 0; b < 4; ++b) {
                out[i * 4 + b] = static_cast<std::uint8_t>(state_[i] >> (8 * b));
            }
        }
    }

private:
    static std::uint32_t rotl(std::uint32_t value, int bits) {
        return (value << bits) | (value >> (32 - bits));
    }
    static std::uint32_t f(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
        return (x & y) | (~x & z);
    }
    static std::uint32_t g(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
        return (x & z) | (y & ~z);
    }
    static std::uint32_t h(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
        return x ^ y ^ z;
    }
    static std::uint32_t i(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
        return y ^ (x | ~z);
    }

    void reset() {
        state_[0] = 0x67452301;
        state_[1] = 0xefcdab89;
        state_[2] = 0x98badcfe;
        state_[3] = 0x10325476;
        count_ = 0;
        used_ = 0;
    }

    void transform(std::uint8_t const block[64]) {
        std::uint32_t x[16];
        for (int n = 0; n < 16; ++n) {
            x[n] = readLE32(block + n * 4);
        }
        std::uint32_t a = state_[0];
        std::uint32_t b = state_[1];
        std::uint32_t c = state_[2];
        std::uint32_t d = state_[3];
        static constexpr std::uint32_t K[64] = {
            0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a,
            0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
            0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340,
            0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
            0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
            0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
            0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
            0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
            0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92,
            0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
            0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
        };

        for (int n = 0; n < 16; n += 4) {
            a = b + rotl(a + f(b, c, d) + x[n + 0] + K[n + 0], 7);
            d = a + rotl(d + f(a, b, c) + x[n + 1] + K[n + 1], 12);
            c = d + rotl(c + f(d, a, b) + x[n + 2] + K[n + 2], 17);
            b = c + rotl(b + f(c, d, a) + x[n + 3] + K[n + 3], 22);
        }
        for (int n = 0; n < 16; n += 4) {
            a = b + rotl(a + g(b, c, d) + x[((n + 0) * 5 + 1) & 15] + K[16 + n + 0], 5);
            d = a + rotl(d + g(a, b, c) + x[((n + 1) * 5 + 1) & 15] + K[16 + n + 1], 9);
            c = d + rotl(c + g(d, a, b) + x[((n + 2) * 5 + 1) & 15] + K[16 + n + 2], 14);
            b = c + rotl(b + g(c, d, a) + x[((n + 3) * 5 + 1) & 15] + K[16 + n + 3], 20);
        }
        for (int n = 0; n < 16; n += 4) {
            a = b + rotl(a + h(b, c, d) + x[((n + 0) * 3 + 5) & 15] + K[32 + n + 0], 4);
            d = a + rotl(d + h(a, b, c) + x[((n + 1) * 3 + 5) & 15] + K[32 + n + 1], 11);
            c = d + rotl(c + h(d, a, b) + x[((n + 2) * 3 + 5) & 15] + K[32 + n + 2], 16);
            b = c + rotl(b + h(c, d, a) + x[((n + 3) * 3 + 5) & 15] + K[32 + n + 3], 23);
        }
        for (int n = 0; n < 16; n += 4) {
            a = b + rotl(a + i(b, c, d) + x[((n + 0) * 7) & 15] + K[48 + n + 0], 6);
            d = a + rotl(d + i(a, b, c) + x[((n + 1) * 7) & 15] + K[48 + n + 1], 10);
            c = d + rotl(c + i(d, a, b) + x[((n + 2) * 7) & 15] + K[48 + n + 2], 15);
            b = c + rotl(b + i(c, d, a) + x[((n + 3) * 7) & 15] + K[48 + n + 3], 21);
        }
        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
    }

    std::uint32_t state_[4];
    std::uint64_t count_;
    std::uint8_t buffer_[64];
    std::size_t used_;
};

// ---------------------------------------------------------------------------
// Key block (Archive::Decrypt, 0x0077ce40 / read_key_block 0x0077db9b).
// ---------------------------------------------------------------------------

std::uint32_t const* crcTable() {
    static std::array<std::uint32_t, 256> table = [] {
        std::array<std::uint32_t, 256> result{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
            }
            result[i] = c;
        }
        return result;
    }();
    return table.data();
}

std::uint32_t rotl32(std::uint32_t value, int bits) {
    return (value << bits) | (value >> (32 - bits));
}

void decodeKeyBlock(std::uint8_t* out, std::uint8_t const* in,
                    std::uint32_t size, std::uint32_t seed) {
    std::uint32_t const* table = crcTable();
    for (std::uint32_t i = 0; i < size; i += 4) {
        std::uint32_t state = 0;
        std::memcpy(&state, in + i, sizeof(state));
        for (std::uint32_t byte = 0; byte < 4; ++byte) {
            std::uint32_t const rot = rotl32(seed + state, 8);
            for (int round = 0; round < 4; ++round) {
                std::uint32_t const index =
                    ((rot >> (8 * round)) ^ state) & 0xff;
                state = (state >> 8) ^ table[index];
            }
            out[i + byte] = static_cast<std::uint8_t>(state);
        }
    }
}

bool readKeyBlock(std::ifstream& file, std::uint64_t fileSize,
                  std::vector<std::uint8_t>& key, bool* found,
                  std::string* error) {
    *found = false;
    key.clear();
    if (fileSize < kHeaderSize + 4) {
        return true;
    }

    std::uint8_t tail[4] = {};
    file.seekg(static_cast<std::streamoff>(fileSize - 4), std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(tail), 4)) {
        return true; // A missing trailer simply means no key block.
    }
    std::uint32_t const blockSize = readLE32(tail);
    if (blockSize < 6 || blockSize > fileSize - 4 ||
        blockSize > fileSize - 4 - kHeaderSize) {
        return true;
    }

    std::uint64_t const blockStart = fileSize - blockSize;
    std::uint8_t prefix[6] = {};
    file.seekg(static_cast<std::streamoff>(blockStart), std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(prefix), 6)) {
        return true;
    }
    if (readLE32(prefix) != kKeyBlockMagic) {
        return true;
    }
    std::uint16_t const keySize = readLE16(prefix + 4);
    if (keySize == 0 || keySize > kMaxKeySize ||
        static_cast<std::uint64_t>(keySize) + 6 > blockSize) {
        setError(error, "archive key block has an invalid key size");
        return false;
    }

    std::vector<std::uint8_t> encoded(
        static_cast<std::size_t>((static_cast<std::uint64_t>(keySize) + 3) & ~3ull),
        0);
    if (!file.read(reinterpret_cast<char*>(encoded.data()),
                   static_cast<std::streamsize>(keySize))) {
        setError(error, "archive key block is truncated");
        return false;
    }

    std::vector<std::uint8_t> decoded(encoded.size(), 0);
    decodeKeyBlock(decoded.data(), encoded.data(), keySize,
                   static_cast<std::uint32_t>(blockStart));
    key.assign(decoded.begin(), decoded.begin() + keySize);
    *found = true;
    return true;
}

void addKeyStream(std::uint8_t* data, std::uint64_t size,
                  std::uint64_t keyOffset,
                  std::vector<std::uint8_t> const& key) {
    if (key.empty()) {
        return;
    }
    std::uint64_t const keySize = key.size();
    for (std::uint64_t i = 0; i < size; ++i) {
        data[i] = static_cast<std::uint8_t>(
            data[i] + key[static_cast<std::size_t>((keyOffset + i) % keySize)]);
    }
}

bool readAt(std::ifstream& file, std::uint64_t offset, void* dst,
            std::uint64_t size) {
    file.clear();
    file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!file) {
        return false;
    }
    if (size == 0) {
        return true;
    }
    file.read(static_cast<char*>(dst), static_cast<std::streamsize>(size));
    return static_cast<std::uint64_t>(file.gcount()) == size;
}

// ---------------------------------------------------------------------------
// Entry streams
// ---------------------------------------------------------------------------

class BigEntryStream final : public Stream {
public:
    BigEntryStream(std::filesystem::path path, std::uint64_t absoluteOffset,
                   std::uint64_t storedSize, std::uint64_t decodedSize,
                   std::uint32_t storage, std::vector<std::uint8_t> key)
        : path_(std::move(path)),
          absolute_offset_(absoluteOffset),
          stored_size_(storedSize),
          size_(decodedSize),
          storage_(storage),
          key_(std::move(key)) {
        file_.open(path_, std::ios::binary);
        if (!file_) {
            error_ = "unable to open archive: " + path_.string();
            return;
        }
        if (compressed()) {
            if (!resetInflater(false)) {
                return;
            }
        }
    }

    ~BigEntryStream() override {
        if (inflater_ready_) {
            inflateEnd(&stream_);
        }
    }

    std::uint64_t Read(void* dst, std::uint64_t count) override {
        if (dst == nullptr || count == 0 || !good_) {
            return 0;
        }
        if (position_ >= size_) {
            return 0;
        }
        count = std::min<std::uint64_t>(count, size_ - position_);
        if (!compressed()) {
            return readStored(dst, count);
        }
        return readCompressed(dst, count);
    }

    bool Seek(std::uint64_t position) override {
        if (position > size_) {
            return false;
        }
        if (!compressed()) {
            position_ = position;
            return true;
        }
        if (position < position_) {
            raw_position_ = 0;
            end_of_input_ = false;
            attempted_raw_ = false;
            if (!resetInflater(false)) {
                return false;
            }
            position_ = 0;
        }
        std::uint8_t scratch[16 * 1024];
        while (position_ < position) {
            std::uint64_t const want =
                std::min<std::uint64_t>(sizeof(scratch), position - position_);
            std::uint64_t const got = readCompressed(scratch, want);
            if (got == 0) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] std::uint64_t Tell() const override { return position_; }
    [[nodiscard]] std::uint64_t Size() const override { return size_; }
    [[nodiscard]] bool Good() const override { return good_; }
    [[nodiscard]] std::string const& LastError() const override { return error_; }

private:
    [[nodiscard]] bool compressed() const noexcept {
        return storage_ == 1 || storage_ == 2;
    }

    bool resetInflater(bool raw) {
        if (inflater_ready_) {
            inflateEnd(&stream_);
            inflater_ready_ = false;
        }
        std::memset(&stream_, 0, sizeof(stream_));
        int const windowBits = raw ? -15 : 15;
        if (inflateInit2(&stream_, windowBits) != Z_OK) {
            good_ = false;
            error_ = "zlib inflateInit2 failed";
            return false;
        }
        inflater_ready_ = true;
        raw_mode_ = raw;
        return true;
    }

    std::uint64_t readStored(void* dst, std::uint64_t count) {
        if (!readAt(file_, absolute_offset_ + position_, dst, count)) {
            good_ = false;
            error_ = "short read from archive payload";
            return 0;
        }
        addKeyStream(static_cast<std::uint8_t*>(dst), count,
                     absolute_offset_ + position_, key_);
        position_ += count;
        return count;
    }

    bool fillInput() {
        if (end_of_input_) {
            return false;
        }
        if (raw_position_ >= stored_size_) {
            end_of_input_ = true;
            return false;
        }
        std::uint64_t const want =
            std::min<std::uint64_t>(sizeof(input_), stored_size_ - raw_position_);
        if (!readAt(file_, absolute_offset_ + raw_position_, input_, want)) {
            good_ = false;
            error_ = "short read from compressed payload";
            return false;
        }
        addKeyStream(input_, want, absolute_offset_ + raw_position_, key_);
        raw_position_ += want;
        stream_.next_in = input_;
        stream_.avail_in = static_cast<uInt>(want);
        return true;
    }

    std::uint64_t readCompressed(void* dst, std::uint64_t count) {
        std::uint64_t produced_total = 0;
        auto* out = static_cast<std::uint8_t*>(dst);

        while (produced_total < count) {
            if (stream_.avail_in == 0 && !end_of_input_ && !fillInput() && !good_) {
                return produced_total;
            }

            uInt const chunk = static_cast<uInt>(
                std::min<std::uint64_t>(count - produced_total,
                                        std::numeric_limits<uInt>::max()));
            stream_.next_out = out + produced_total;
            stream_.avail_out = chunk;

            int const rc = inflate(&stream_, Z_NO_FLUSH);
            std::uint64_t const produced = chunk - stream_.avail_out;
            produced_total += produced;
            position_ += produced;

            if (rc == Z_STREAM_END) {
                if (raw_position_ < stored_size_ && stream_.avail_in != 0) {
                    // Ignore trailing bytes, matching the retail reader.
                }
                return produced_total;
            }
            if (rc == Z_DATA_ERROR && !raw_mode_ && !attempted_raw_ &&
                position_ == 0 && produced_total == 0) {
                // Some mod tools store a raw deflate stream instead of a zlib
                // wrapper. Retry once from the beginning.
                attempted_raw_ = true;
                raw_position_ = 0;
                end_of_input_ = false;
                if (!resetInflater(true)) {
                    return 0;
                }
                continue;
            }
            if (rc != Z_OK && rc != Z_BUF_ERROR) {
                good_ = false;
                error_ = "zlib inflate failed with code " + std::to_string(rc);
                return produced_total;
            }
            if (produced == 0 && stream_.avail_in == 0 && end_of_input_) {
                good_ = false;
                error_ = "compressed payload ended before the decoded size";
                return produced_total;
            }
            if (rc == Z_BUF_ERROR && produced == 0 && end_of_input_) {
                good_ = false;
                error_ = "truncated compressed payload";
                return produced_total;
            }
        }
        return produced_total;
    }

    std::filesystem::path path_;
    std::ifstream file_;
    std::uint64_t absolute_offset_ = 0;
    std::uint64_t stored_size_ = 0;
    std::uint64_t size_ = 0;
    std::uint32_t storage_ = 0;
    std::vector<std::uint8_t> key_;
    std::uint64_t position_ = 0;
    std::uint64_t raw_position_ = 0;
    std::uint8_t input_[64 * 1024] = {};
    z_stream stream_{};
    bool inflater_ready_ = false;
    bool raw_mode_ = false;
    bool attempted_raw_ = false;
    bool end_of_input_ = false;
    bool good_ = true;
    std::string error_;
};

}  // namespace

// ---------------------------------------------------------------------------
// BigArchive
// ---------------------------------------------------------------------------

struct BigArchive::Impl {
    std::filesystem::path path;
    std::uint32_t version = 0;
    std::uint64_t file_size = 0;
    std::uint64_t file_data_offset = 0;
    bool root_hash_verified = false;
    bool has_key_stream = false;
    std::vector<std::uint8_t> key;
    std::vector<BigEntry> entries;
    std::unordered_map<std::string, std::size_t> index;
    OpenOptions options;
};

namespace {

void walkFolder(std::uint8_t const* root, std::uint64_t rootSize,
                std::uint64_t folderOffset, std::uint64_t folderCount,
                std::uint64_t fileOffset, std::uint64_t fileCount,
                std::uint64_t stringOffset, std::uint16_t index,
                std::string const& parent, int depth,
                std::vector<std::uint8_t>& active,
                std::uint64_t& visits, std::uint64_t visitBudget,
                std::vector<BigEntry>& entries,
                std::unordered_map<std::string, std::size_t>& entryIndex,
                OpenOptions const& options) {
    if (index >= folderCount || depth > 64) {
        return;
    }
    if (active[index] != 0) {
        return; // Cycle in a malformed index.
    }
    if (++visits > visitBudget) {
        return;
    }
    active[index] = 1;

    std::uint8_t const* folder = root + folderOffset + index * kFolderEntrySize;
    std::string const folderName =
        normalizeOrEmpty(cStringAt(root, rootSize, stringOffset,
                                   readLE32(folder)));
    std::string childPath = parent;
    if (!folderName.empty()) {
        if (parent.empty() || folderName.find('/') != std::string::npos) {
            childPath = folderName;
        } else {
            childPath = parent + "/" + folderName;
        }
    }

    std::uint16_t const fileBegin = readLE16(folder + 0x08);
    std::uint16_t const fileEnd = readLE16(folder + 0x0a);
    for (std::uint32_t i = fileBegin;
         i < fileEnd && static_cast<std::uint64_t>(i) < fileCount; ++i) {
        std::uint8_t const* file = root + fileOffset + i * kFileEntrySize;
        std::string const fileName =
            normalizeOrEmpty(cStringAt(root, rootSize, stringOffset,
                                       readLE32(file)));
        if (fileName.empty()) {
            continue;
        }
        std::string fullPath = childPath.empty() ? fileName
                                                 : childPath + "/" + fileName;
        auto normalized = NormalizePath(fullPath);
        if (!normalized) {
            continue;
        }
        std::uint8_t const packed = file[4];
        std::uint32_t const flags = packed & 0x0f;
        std::uint32_t const storage = packed >> 4;
        if (storage > 2) {
            continue; // Unknown storage method: do not advertise the entry.
        }
        BigEntry entry;
        entry.path = std::move(*normalized);
        entry.flags = flags;
        entry.storage = storage;
        entry.file_offset = readLE32(file + 5);
        entry.stored_size = readLE32(file + 9);
        entry.size = readLE32(file + 13);
        if (storage == 0 && entry.size != entry.stored_size) {
            entry.size = entry.stored_size;
        }
        if (storage != 0 && entry.stored_size > 0 &&
            entry.size > entry.stored_size * 1032ull + 64ull) {
            continue; // decompression bomb guard
        }
        if (options.max_entry_size > 0 && entry.size > options.max_entry_size) {
            continue;
        }
        if (entryIndex.find(entry.path) == entryIndex.end()) {
            entryIndex.emplace(entry.path, entries.size());
            entries.push_back(std::move(entry));
        }
    }

    std::uint16_t const folderBegin = readLE16(folder + 0x04);
    std::uint16_t const folderEnd = readLE16(folder + 0x06);
    for (std::uint32_t i = folderBegin;
         i < folderEnd && static_cast<std::uint64_t>(i) < folderCount; ++i) {
        if (i == index) {
            continue;
        }
        walkFolder(root, rootSize, folderOffset, folderCount, fileOffset,
                   fileCount, stringOffset, static_cast<std::uint16_t>(i),
                   childPath, depth + 1, active, visits, visitBudget, entries,
                   entryIndex, options);
    }

    active[index] = 0;
}

}  // namespace

BigArchive::BigArchive(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

BigArchive::~BigArchive() = default;

std::shared_ptr<BigArchive> BigArchive::Open(std::filesystem::path const& path,
                                             OpenOptions const& options,
                                             std::string* error) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        setError(error, "not a regular file: " + path.string());
        return nullptr;
    }
    std::uint64_t const fileSize = std::filesystem::file_size(path, ec);
    if (ec) {
        setError(error, "cannot stat " + path.string() + ": " + ec.message());
        return nullptr;
    }
    if (fileSize < kHeaderSize + kRootHeaderSize) {
        setError(error, "file is too small to be a .big archive");
        return nullptr;
    }

    std::ifstream file(path, std::ios::binary);
    if (!file) {
        setError(error, "cannot open " + path.string());
        return nullptr;
    }

    auto impl = std::make_shared<Impl>();
    impl->path = path;
    impl->file_size = fileSize;

    if (options.allow_key_block) {
        if (!readKeyBlock(file, fileSize, impl->key, &impl->has_key_stream,
                          error)) {
            return nullptr;
        }
    }

    std::uint8_t header[kHeaderSize] = {};
    if (!readAt(file, 0, header, sizeof(header))) {
        setError(error, "cannot read the archive header");
        return nullptr;
    }
    addKeyStream(header, sizeof(header), 0, impl->key);

    if (std::memcmp(header, kArchiveSignature, sizeof(kArchiveSignature)) != 0) {
        setError(error, "missing _ARCHIVE signature");
        return nullptr;
    }
    impl->version = readLE32(header + 0x08);
    if (impl->version != kArchiveVersion) {
        setError(error, "unsupported _ARCHIVE version " +
                            std::to_string(impl->version));
        return nullptr;
    }

    std::uint32_t const rootBlockSize = readLE32(header + 0xac);
    std::uint64_t const fileDataOffset = readLE32(header + 0xb0);
    if (rootBlockSize < kRootHeaderSize ||
        rootBlockSize > options.max_root_block_size ||
        kHeaderSize + rootBlockSize > fileSize) {
        setError(error, "invalid root block size");
        return nullptr;
    }
    if (fileDataOffset < kHeaderSize + rootBlockSize ||
        fileDataOffset > fileSize) {
        setError(error, "invalid file data offset");
        return nullptr;
    }
    impl->file_data_offset = fileDataOffset;

    std::vector<std::uint8_t> root(rootBlockSize);
    if (!readAt(file, kHeaderSize, root.data(), rootBlockSize)) {
        setError(error, "cannot read the root block");
        return nullptr;
    }
    addKeyStream(root.data(), rootBlockSize, kHeaderSize, impl->key);

    if (options.verify_root_hash) {
        Md5 md5;
        md5.update(kArchiveRootKey, sizeof(kArchiveRootKey) - 1);
        md5.update(root.data(), root.size());
        std::uint8_t digest[16] = {};
        md5.final(digest);
        if (std::memcmp(digest, header + 0x9c, 16) != 0) {
            setError(error, "root block MD5 mismatch");
            return nullptr;
        }
        impl->root_hash_verified = true;
    }

    if (rootBlockSize < kRootHeaderSize) {
        setError(error, "root block is smaller than ArchiveRoot");
        return nullptr;
    }
    std::uint8_t const* rootData = root.data();
    std::uint64_t const tocOffset = readLE32(rootData + 0x00);
    std::uint16_t const tocCount = readLE16(rootData + 0x04);
    std::uint64_t const folderOffset = readLE32(rootData + 0x06);
    std::uint16_t const folderCount = readLE16(rootData + 0x0a);
    std::uint64_t const fileOffset = readLE32(rootData + 0x0c);
    std::uint16_t const fileCount = readLE16(rootData + 0x10);
    std::uint64_t const stringOffset = readLE32(rootData + 0x12);

    std::uint64_t tocEnd = 0;
    std::uint64_t folderEnd = 0;
    std::uint64_t fileEnd = 0;
    if (!fits(rootBlockSize, tocOffset, tocCount, kTocEntrySize, &tocEnd) ||
        !fits(rootBlockSize, folderOffset, folderCount, kFolderEntrySize,
              &folderEnd) ||
        !fits(rootBlockSize, fileOffset, fileCount, kFileEntrySize, &fileEnd) ||
        stringOffset > rootBlockSize) {
        setError(error, "root block table bounds are invalid");
        return nullptr;
    }
    (void)tocEnd;
    (void)folderEnd;
    (void)fileEnd;

    std::vector<std::uint8_t> active(folderCount, 0);
    std::uint64_t visits = 0;
    std::uint64_t const visitBudget =
        static_cast<std::uint64_t>(folderCount) * 8 + 1024;
    impl->options = options;
    std::size_t const entriesBefore = impl->entries.size();
    for (std::uint32_t i = 0; i < tocCount; ++i) {
        std::uint8_t const* toc = rootData + tocOffset + i * kTocEntrySize;
        std::uint16_t const rootFolder = readLE16(toc + 0x88);
        walkFolder(rootData, rootBlockSize, folderOffset, folderCount,
                   fileOffset, fileCount, stringOffset, rootFolder, "", 0,
                   active, visits, visitBudget, impl->entries, impl->index,
                   options);
        if (impl->entries.size() > entriesBefore + 4'000'000ull) {
            setError(error, "archive index is unreasonably large");
            return nullptr;
        }
    }

    for (BigEntry const& entry : impl->entries) {
        std::uint64_t const absolute = fileDataOffset + entry.file_offset;
        if (absolute < fileDataOffset || absolute > fileSize ||
            entry.stored_size > fileSize - absolute) {
            setError(error, "entry payload is outside the archive: " + entry.path);
            return nullptr;
        }
    }

    return std::shared_ptr<BigArchive>(new BigArchive(std::move(impl)));
}

std::filesystem::path const& BigArchive::SourcePath() const {
    return impl_->path;
}

std::uint32_t BigArchive::Version() const { return impl_->version; }

std::uint64_t BigArchive::FileDataOffset() const {
    return impl_->file_data_offset;
}

std::uint64_t BigArchive::FileSize() const { return impl_->file_size; }

bool BigArchive::RootHashVerified() const { return impl_->root_hash_verified; }

bool BigArchive::HasKeyStream() const { return impl_->has_key_stream; }

std::vector<BigEntry> const& BigArchive::Entries() const {
    return impl_->entries;
}

BigEntry const* BigArchive::Find(std::string_view path) const {
    auto normalized = NormalizePath(path);
    if (!normalized) {
        return nullptr;
    }
    auto it = impl_->index.find(*normalized);
    if (it == impl_->index.end()) {
        return nullptr;
    }
    return &impl_->entries[it->second];
}

std::vector<std::string> BigArchive::List(std::string_view wildcard) const {
    std::vector<std::string> result;
    auto normalized = NormalizePath(wildcard.empty() ? "*" : wildcard);
    if (!normalized) {
        return result;
    }
    for (BigEntry const& entry : impl_->entries) {
        if (WildcardMatch(*normalized, entry.path)) {
            result.push_back(entry.path);
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}

std::unique_ptr<Stream> BigArchive::OpenEntry(std::string_view path,
                                              std::string* error) const {
    BigEntry const* entry = Find(path);
    if (entry == nullptr) {
        setError(error, "entry not found: " + std::string(path));
        return nullptr;
    }
    std::uint64_t const absolute = impl_->file_data_offset + entry->file_offset;
    if (absolute < impl_->file_data_offset ||
        entry->stored_size > impl_->file_size - absolute) {
        setError(error, "entry payload is outside the archive");
        return nullptr;
    }
    auto stream = std::make_unique<BigEntryStream>(
        impl_->path, absolute, entry->stored_size, entry->size, entry->storage,
        impl_->key);
    if (!stream->Good()) {
        setError(error, stream->LastError());
        return nullptr;
    }
    return stream;
}

bool BigArchive::ReadEntry(std::string_view path,
                           std::vector<std::uint8_t>& out,
                           std::string* error) const {
    BigEntry const* entry = Find(path);
    if (entry == nullptr) {
        setError(error, "entry not found: " + std::string(path));
        return false;
    }
    if (entry->size > std::numeric_limits<std::size_t>::max()) {
        setError(error, "entry is too large for this host");
        return false;
    }
    if (impl_->options.max_entry_size > 0 &&
        entry->size > impl_->options.max_entry_size) {
        setError(error, "entry exceeds maximum permitted size (" +
                            std::to_string(impl_->options.max_entry_size) + ")");
        return false;
    }
    auto stream = OpenEntry(path, error);
    if (!stream) {
        return false;
    }
    out.resize(static_cast<std::size_t>(entry->size));
    if (!stream->ReadAll(out)) {
        setError(error, stream->LastError());
        return false;
    }
    if (out.size() != entry->size) {
        setError(error, "decoded size does not match the index");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Stream helpers
// ---------------------------------------------------------------------------

bool Stream::ReadExact(void* dst, std::uint64_t count) {
    auto* bytes = static_cast<std::uint8_t*>(dst);
    std::uint64_t done = 0;
    while (done < count) {
        std::uint64_t const got = Read(bytes + done, count - done);
        if (got == 0) {
            return false;
        }
        done += got;
    }
    return true;
}

bool Stream::ReadAll(std::vector<std::uint8_t>& out) {
    std::uint64_t const total = Size();
    if (total > std::numeric_limits<std::size_t>::max()) {
        return false;
    }
    out.resize(static_cast<std::size_t>(total));
    if (total == 0) {
        return true;
    }
    return ReadExact(out.data(), total);
}

}  // namespace hwrm::vfs
