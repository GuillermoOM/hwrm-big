#pragma once
// =============================================================================
// hwrm-big: reader for Relic `_ARCHIVE` version 2 `.big` files (Homeworld
// Remastered) and a layered virtual file system over them.
// =============================================================================
// Layout read by BigArchive:
//
//   0x000  ArchiveHeader (0xb4 bytes): "_ARCHIVE", version 2, MD5 hashes,
//          UTF-16 nicename, root-block size, file-data offset.
//   0x0b4  root block: ArchiveRoot + TOC/Folder/File tables + string database.
//   ...    file data; each payload is at FileDataOffset + FileEntry::FileOffset.
//   EOF    optional appended keystream block (magic 0xdeadbe7a).
//
// All offsets are stored in 64-bit fields. Nothing in this interface truncates
// a file position or dereferences an unaligned on-disk structure.
// =============================================================================

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hwrm::vfs {

struct OpenOptions {
    // Verify md5(root security key || decoded root block). This is the retail
    // integrity check and catches a wrong key or a truncated/corrupt index.
    bool verify_root_hash = true;
    // Decode the optional appended key block when it is present and valid.
    // Retail Homeworld Remastered archives are plaintext; some mod tools emit
    // the obfuscated variant.
    bool allow_key_block = true;
    // Upper bound for the decoded index. The root block is normally a few MiB.
    std::uint64_t max_root_block_size = 64ull * 1024ull * 1024ull;
    // Upper bound for an individual decompressed file payload (default 512 MiB).
    std::uint64_t max_entry_size = 512ull * 1024ull * 1024ull;
};

// Normalizes a game path: backslashes become '/', empty and "." components
// are dropped, ASCII letters are lowercased, and "..", drive letters and
// control characters are rejected. Returns nullopt for an unsafe path.
[[nodiscard]] std::optional<std::string> NormalizePath(std::string_view path);

// Case-sensitive wildcard match on an already-normalized path. '*' matches
// any sequence (including '/'), '?' matches one byte.
[[nodiscard]] bool WildcardMatch(std::string_view pattern, std::string_view text);

// -----------------------------------------------------------------------------
// Streams
// -----------------------------------------------------------------------------

class Stream {
public:
    virtual ~Stream() = default;

    Stream(Stream const&) = delete;
    Stream& operator=(Stream const&) = delete;

    // Reads up to `count` bytes. Returns the number read; 0 means end of
    // stream or an error (check Good()). Never writes past `count`.
    virtual std::uint64_t Read(void* dst, std::uint64_t count) = 0;
    virtual bool Seek(std::uint64_t position) = 0;
    [[nodiscard]] virtual std::uint64_t Tell() const = 0;
    [[nodiscard]] virtual std::uint64_t Size() const = 0;
    [[nodiscard]] virtual bool Good() const = 0;
    [[nodiscard]] virtual std::string const& LastError() const = 0;

    bool ReadExact(void* dst, std::uint64_t count);
    bool ReadAll(std::vector<std::uint8_t>& out);

protected:
    Stream() = default;
};

// -----------------------------------------------------------------------------
// .big archive
// -----------------------------------------------------------------------------

struct BigEntry {
    std::string path;             // normalized, lowercase, '/'-separated
    std::uint32_t flags = 0;      // FileEntry low nibble
    std::uint32_t storage = 0;    // 0 store, 1 stream-zlib, 2 buffer-zlib
    std::uint64_t file_offset = 0;// relative to BigArchive::FileDataOffset()
    std::uint64_t stored_size = 0;
    std::uint64_t size = 0;       // decoded size

    [[nodiscard]] bool compressed() const noexcept {
        return storage == 1 || storage == 2;
    }
};

class BigArchive {
public:
    // Returns null and fills `error` when the file is not a readable v2
    // archive. The reader is read-only and safe for concurrent OpenEntry()
    // calls; each stream owns its own file handle.
    static std::shared_ptr<BigArchive> Open(std::filesystem::path const& path,
                                            OpenOptions const& options = {},
                                            std::string* error = nullptr);

    ~BigArchive();
    BigArchive(BigArchive const&) = delete;
    BigArchive& operator=(BigArchive const&) = delete;

    [[nodiscard]] std::filesystem::path const& SourcePath() const;
    [[nodiscard]] std::uint32_t Version() const;
    [[nodiscard]] std::uint64_t FileDataOffset() const;
    [[nodiscard]] std::uint64_t FileSize() const;
    [[nodiscard]] bool RootHashVerified() const;
    [[nodiscard]] bool HasKeyStream() const;

    [[nodiscard]] std::vector<BigEntry> const& Entries() const;
    [[nodiscard]] BigEntry const* Find(std::string_view path) const;
    [[nodiscard]] std::vector<std::string> List(std::string_view wildcard = "*") const;

    // Opens one entry. Compressed entries are inflated incrementally.
    [[nodiscard]] std::unique_ptr<Stream> OpenEntry(std::string_view path,
                                                   std::string* error = nullptr) const;
    bool ReadEntry(std::string_view path, std::vector<std::uint8_t>& out,
                   std::string* error = nullptr) const;

private:
    struct Impl;
    explicit BigArchive(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
};

// -----------------------------------------------------------------------------
// Layered VFS
// -----------------------------------------------------------------------------

struct MountRecord {
    enum class Kind { Directory, Archive };
    Kind kind = Kind::Directory;
    std::string path;
    std::string prefix;
    int priority = 0;
    std::uint64_t sequence = 0;
};

struct FileInfo {
    std::string path;
    std::uint64_t size = 0;
    bool compressed = false;
    std::string source;
};

class VFS {
public:
    VFS();
    ~VFS();
    VFS(VFS const&) = delete;
    VFS& operator=(VFS const&) = delete;

    // Higher priority wins. At equal priority the later mount wins. A
    // non-empty `mount_point` scopes the mount below that virtual directory.
    // Base archives normally use 0, patches 100, user mods 200+.
    bool MountDirectory(std::filesystem::path const& directory,
                        std::string mount_point = {},
                        int priority = 0,
                        std::string* error = nullptr);
    bool MountArchive(std::filesystem::path const& archive,
                      std::string mount_point = {},
                      int priority = 0,
                      std::string* error = nullptr);

    void Clear();
    [[nodiscard]] bool Empty() const;
    [[nodiscard]] std::vector<MountRecord> Mounts() const;

    [[nodiscard]] bool Exists(std::string_view path) const;
    [[nodiscard]] bool IsFile(std::string_view path) const;
    [[nodiscard]] bool IsDirectory(std::string_view path) const;

    [[nodiscard]] std::unique_ptr<Stream> Open(std::string_view path,
                                               std::string* error = nullptr) const;
    bool ReadFile(std::string_view path, std::vector<std::uint8_t>& out,
                  std::string* error = nullptr) const;

    // Returns every path matching the wildcard after overlay resolution.
    [[nodiscard]] std::vector<FileInfo> List(std::string_view wildcard = "*") const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace hwrm::vfs
