// =============================================================================
// hwrm-big - layered virtual file system
// =============================================================================
// Mount precedence is explicit: higher priority wins and, at equal priority,
// the later mount wins. The layout:
//
//     user mod directory  (priority 200+)
//     patch archives      (priority 100)
//     base .big archives  (priority 0)
//
// The resolver never trusts an asset path: "..", drive letters and control
// characters are rejected before a directory or archive lookup happens.
// =============================================================================

#include "hwrm_big/VFS.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace hwrm::vfs {
namespace {

void setError(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

bool isSeparator(char c) { return c == '/' || c == '\\'; }

class FileStream final : public Stream {
public:
    FileStream(std::filesystem::path path, std::uint64_t size)
        : path_(std::move(path)), size_(size) {
        file_.open(path_, std::ios::binary);
        if (!file_) {
            good_ = false;
            error_ = "unable to open " + path_.string();
        }
    }

    std::uint64_t Read(void* dst, std::uint64_t count) override {
        if (!good_ || dst == nullptr || count == 0 || position_ >= size_) {
            return 0;
        }
        std::uint64_t const take =
            std::min<std::uint64_t>(count, size_ - position_);
        file_.clear();
        file_.seekg(static_cast<std::streamoff>(position_), std::ios::beg);
        if (!file_) {
            good_ = false;
            error_ = "seek failed on " + path_.string();
            return 0;
        }
        file_.read(static_cast<char*>(dst),
                   static_cast<std::streamsize>(take));
        std::uint64_t const got = static_cast<std::uint64_t>(file_.gcount());
        position_ += got;
        if (got != take) {
            good_ = false;
            error_ = "short read from " + path_.string();
        }
        return got;
    }

    bool Seek(std::uint64_t position) override {
        if (position > size_) {
            return false;
        }
        position_ = position;
        return true;
    }

    [[nodiscard]] std::uint64_t Tell() const override { return position_; }
    [[nodiscard]] std::uint64_t Size() const override { return size_; }
    [[nodiscard]] bool Good() const override { return good_; }
    [[nodiscard]] std::string const& LastError() const override {
        return error_;
    }

private:
    std::filesystem::path path_;
    std::ifstream file_;
    std::uint64_t size_ = 0;
    std::uint64_t position_ = 0;
    bool good_ = true;
    std::string error_;
};

struct Mount {
    MountRecord record;
    std::filesystem::path directory;
    std::shared_ptr<BigArchive> archive;
    std::unordered_map<std::string, std::filesystem::path> disk_files;
    std::unordered_set<std::string> disk_directories;
};

bool precedence(Mount const& a, Mount const& b) {
    if (a.record.priority != b.record.priority) {
        return a.record.priority > b.record.priority;
    }
    return a.record.sequence > b.record.sequence;
}

bool scopedRelative(Mount const& mount, std::string_view path,
                    std::string& relative) {
    if (mount.record.prefix.empty()) {
        relative.assign(path);
        return true;
    }
    std::string_view prefix = mount.record.prefix;
    if (path.size() < prefix.size() ||
        path.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }
    if (path.size() == prefix.size()) {
        relative.clear();
        return true;
    }
    if (path[prefix.size()] != '/') {
        return false;
    }
    relative.assign(path.substr(prefix.size() + 1));
    return true;
}

std::string mountSource(Mount const& mount) {
    return mount.record.path;
}

}  // namespace

std::optional<std::string> NormalizePath(std::string_view path) {
    if (path.size() > 4096) {
        return std::nullopt;
    }

    std::string result;
    std::size_t position = 0;
    while (position < path.size()) {
        while (position < path.size() && isSeparator(path[position])) {
            ++position;
        }
        std::size_t const begin = position;
        while (position < path.size() && !isSeparator(path[position])) {
            unsigned char const c =
                static_cast<unsigned char>(path[position]);
            if (c < 0x20 || c == 0x7f || c == ':') {
                return std::nullopt;
            }
            ++position;
        }
        std::string_view component = path.substr(begin, position - begin);
        if (component.empty() || component == ".") {
            continue;
        }
        if (component == "..") {
            return std::nullopt;
        }
        if (!result.empty()) {
            result.push_back('/');
        }
        for (char c : component) {
            if (c >= 'A' && c <= 'Z') {
                result.push_back(static_cast<char>(c - 'A' + 'a'));
            } else {
                result.push_back(c);
            }
        }
    }
    return result;
}

bool WildcardMatch(std::string_view pattern, std::string_view text) {
    std::size_t p = 0;
    std::size_t t = 0;
    std::size_t star = std::string_view::npos;
    std::size_t starText = 0;

    while (t < text.size()) {
        if (p < pattern.size() &&
            (pattern[p] == '?' || pattern[p] == text[t])) {
            ++p;
            ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            starText = t;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            t = ++starText;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

// ---------------------------------------------------------------------------
// VFS
// ---------------------------------------------------------------------------

struct VFS::Impl {
    std::vector<Mount> mounts;
    std::uint64_t next_sequence = 1;
};

VFS::VFS() : impl_(std::make_unique<Impl>()) {}
VFS::~VFS() = default;

bool VFS::MountDirectory(std::filesystem::path const& directory,
                         std::string mount_point, int priority,
                         std::string* error) {
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec)) {
        setError(error, "not a directory: " + directory.string());
        return false;
    }

    std::string prefix;
    if (!mount_point.empty()) {
        auto normalized = NormalizePath(mount_point);
        if (!normalized) {
            setError(error, "invalid mount point: " + mount_point);
            return false;
        }
        prefix = std::move(*normalized);
    }

    std::filesystem::path absolute = std::filesystem::absolute(directory, ec);
    if (ec) {
        setError(error, "cannot resolve " + directory.string() + ": " +
                            ec.message());
        return false;
    }

    Mount mount;
    mount.record.kind = MountRecord::Kind::Directory;
    mount.record.path = absolute.string();
    mount.record.prefix = std::move(prefix);
    mount.record.priority = priority;
    mount.record.sequence = impl_->next_sequence++;
    mount.directory = absolute;

    // Index directory recursively so lookups are case-insensitive on Linux
    // and avoid walking disk on every Exists/Open/IsDirectory.
    for (auto const& entry : std::filesystem::recursive_directory_iterator(
             absolute, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) {
            break;
        }
        auto rel = std::filesystem::relative(entry.path(), absolute, ec);
        if (ec) {
            continue;
        }
        auto norm = NormalizePath(rel.generic_string());
        if (!norm) {
            continue;
        }
        if (entry.is_regular_file(ec)) {
            mount.disk_files.emplace(*norm, entry.path());
        } else if (entry.is_directory(ec)) {
            mount.disk_directories.insert(*norm);
        }
    }
    for (auto const& pair : mount.disk_files) {
        std::string_view p = pair.first;
        for (std::size_t slash = p.find('/'); slash != std::string_view::npos;
             slash = p.find('/', slash + 1)) {
            mount.disk_directories.insert(std::string(p.substr(0, slash)));
        }
    }

    impl_->mounts.push_back(std::move(mount));
    std::stable_sort(impl_->mounts.begin(), impl_->mounts.end(), precedence);
    return true;
}

bool VFS::MountArchive(std::filesystem::path const& archive,
                       std::string mount_point, int priority,
                       std::string* error) {
    std::string prefix;
    if (!mount_point.empty()) {
        auto normalized = NormalizePath(mount_point);
        if (!normalized) {
            setError(error, "invalid mount point: " + mount_point);
            return false;
        }
        prefix = std::move(*normalized);
    }

    auto opened = BigArchive::Open(archive, {}, error);
    if (!opened) {
        return false;
    }

    Mount mount;
    mount.record.kind = MountRecord::Kind::Archive;
    mount.record.path = opened->SourcePath().string();
    mount.record.prefix = std::move(prefix);
    mount.record.priority = priority;
    mount.record.sequence = impl_->next_sequence++;
    mount.archive = std::move(opened);
    impl_->mounts.push_back(std::move(mount));
    std::stable_sort(impl_->mounts.begin(), impl_->mounts.end(), precedence);
    return true;
}

void VFS::Clear() {
    impl_->mounts.clear();
    impl_->next_sequence = 1;
}

bool VFS::Empty() const { return impl_->mounts.empty(); }

std::vector<MountRecord> VFS::Mounts() const {
    std::vector<MountRecord> result;
    result.reserve(impl_->mounts.size());
    for (Mount const& mount : impl_->mounts) {
        result.push_back(mount.record);
    }
    return result;
}

bool VFS::Exists(std::string_view path) const {
    auto normalized = NormalizePath(path);
    if (!normalized || normalized->empty()) {
        return false;
    }
    for (Mount const& mount : impl_->mounts) {
        std::string relative;
        if (!scopedRelative(mount, *normalized, relative) || relative.empty()) {
            continue;
        }
        if (mount.record.kind == MountRecord::Kind::Archive) {
            if (mount.archive->Find(relative) != nullptr) {
                return true;
            }
        } else {
            if (mount.disk_files.find(relative) != mount.disk_files.end()) {
                return true;
            }
        }
    }
    return false;
}

bool VFS::IsFile(std::string_view path) const { return Exists(path); }

bool VFS::IsDirectory(std::string_view path) const {
    auto normalized = NormalizePath(path);
    if (!normalized) {
        return false;
    }
    for (Mount const& mount : impl_->mounts) {
        std::string relative;
        if (!scopedRelative(mount, *normalized, relative)) {
            continue;
        }
        if (mount.record.kind == MountRecord::Kind::Archive) {
            if (relative.empty()) {
                return true;
            }
            std::string const prefix = relative + "/";
            for (BigEntry const& entry : mount.archive->Entries()) {
                if (entry.path.size() > prefix.size() &&
                    entry.path.compare(0, prefix.size(), prefix) == 0) {
                    return true;
                }
            }
        } else {
            if (relative.empty() ||
                mount.disk_directories.find(relative) != mount.disk_directories.end()) {
                return true;
            }
        }
    }
    return false;
}

std::unique_ptr<Stream> VFS::Open(std::string_view path,
                                  std::string* error) const {
    auto normalized = NormalizePath(path);
    if (!normalized || normalized->empty()) {
        setError(error, "invalid path: " + std::string(path));
        return nullptr;
    }

    for (Mount const& mount : impl_->mounts) {
        std::string relative;
        if (!scopedRelative(mount, *normalized, relative) || relative.empty()) {
            continue;
        }
        if (mount.record.kind == MountRecord::Kind::Archive) {
            BigEntry const* entry = mount.archive->Find(relative);
            if (entry == nullptr) {
                continue;
            }
            std::string openError;
            auto stream = mount.archive->OpenEntry(relative, &openError);
            if (!stream) {
                setError(error, "cannot open " + *normalized + " from " +
                                    mount.archive->SourcePath().string() + ": " +
                                    openError);
                return nullptr;
            }
            return stream;
        }

        auto it = mount.disk_files.find(relative);
        if (it == mount.disk_files.end()) {
            continue;
        }
        std::filesystem::path const& full = it->second;
        std::error_code ec;
        std::uint64_t const size = std::filesystem::file_size(full, ec);
        if (ec) {
            setError(error, "cannot stat " + full.string() + ": " +
                                ec.message());
            return nullptr;
        }
        auto stream = std::make_unique<FileStream>(full, size);
        if (!stream->Good()) {
            setError(error, stream->LastError());
            return nullptr;
        }
        return stream;
    }

    setError(error, "file not found: " + *normalized);
    return nullptr;
}

bool VFS::ReadFile(std::string_view path, std::vector<std::uint8_t>& out,
                   std::string* error) const {
    auto stream = Open(path, error);
    if (!stream) {
        return false;
    }
    if (!stream->ReadAll(out)) {
        setError(error, stream->LastError());
        return false;
    }
    return true;
}

std::vector<FileInfo> VFS::List(std::string_view wildcard) const {
    std::vector<FileInfo> result;
    std::unordered_set<std::string> seen;
    auto normalized = NormalizePath(wildcard.empty() ? "*" : wildcard);
    if (!normalized) {
        return result;
    }

    auto add = [&](std::string const& path, std::uint64_t size,
                   bool compressed, Mount const& mount) {
        if (!WildcardMatch(*normalized, path)) {
            return;
        }
        if (!seen.insert(path).second) {
            return;
        }
        FileInfo info;
        info.path = path;
        info.size = size;
        info.compressed = compressed;
        info.source = mountSource(mount);
        result.push_back(std::move(info));
    };

    for (Mount const& mount : impl_->mounts) {
        if (mount.record.kind == MountRecord::Kind::Archive) {
            for (BigEntry const& entry : mount.archive->Entries()) {
                std::string full = mount.record.prefix.empty()
                                       ? entry.path
                                       : mount.record.prefix + "/" + entry.path;
                add(full, entry.size, entry.compressed(), mount);
            }
            continue;
        }

        for (auto const& pair : mount.disk_files) {
            std::string const& relative = pair.first;
            std::string full = mount.record.prefix.empty()
                                   ? relative
                                   : mount.record.prefix + "/" + relative;
            std::error_code ec;
            std::uint64_t const size =
                std::filesystem::file_size(pair.second, ec);
            add(full, ec ? 0 : size, false, mount);
        }
    }

    std::sort(result.begin(), result.end(),
              [](FileInfo const& a, FileInfo const& b) {
                  return a.path < b.path;
              });
    return result;
}

}  // namespace hwrm::vfs
