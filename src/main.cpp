// hwrm_big: list, read and extract files from Relic `.big` archives (Homeworld Remastered).
//
//   hwrm_big list    [SOURCES] [PATTERN...]          names (add -l for sizes and the mount each came from)
//   hwrm_big extract [SOURCES] [PATTERN...] -o DIR   writes the matching files below DIR, keeping their paths
//   hwrm_big cat     [SOURCES] PATH                  writes one file to stdout
//   hwrm_big info    [SOURCES]                       header facts of each archive: version, files, hash check
//
// SOURCES, layered like the game mounts them (a later one wins where two hold the same path):
//   -a, --archive FILE   one .big archive
//   --data DIR           every *.big in DIR, by name (the retail Data directory)
//   --loose DIR          a directory of loose files (a mod's data folder), which overrides what was mounted before it
// With no source, the retail Data directory is used: HWRM_RETAIL_DATA, else HWRM_ROOT/Data.
//
// PATTERN is a path inside the archives, a directory (everything below it), or a wildcard ('*' any run
// of bytes including '/', '?' one byte); case does not matter. No pattern means everything.
// Write the pattern in quotes so the shell leaves the '*' alone.
//
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "hwrm_big/VFS.h"

namespace fs = std::filesystem;
using namespace hwrm::vfs;

namespace {

struct Options {
    std::string command;
    std::vector<std::string> patterns;
    std::vector<std::pair<char, fs::path>> sources;   // 'a' archive, 'd' data directory, 'l' loose directory
    fs::path out;
    bool long_list = false;
    bool quiet = false;
};

void Usage(std::FILE* to) {
    std::fputs(
        "usage: hwrm_big list|extract|cat|info [SOURCE...] [PATTERN...] [options]\n"
        "\n"
        "  list     print the matching paths (-l: size, compression, and the archive each comes from)\n"
        "  extract  write the matching files below -o DIR, keeping their paths\n"
        "  cat      write one file to stdout\n"
        "  info     print each archive's version, file count, size and whether its index hash checks out\n"
        "\n"
        "sources (a later one wins where two hold the same path):\n"
        "  -a, --archive FILE   one .big archive\n"
        "  --data DIR           every *.big in DIR, by name\n"
        "  --loose DIR          a directory of loose files, such as a mod's data folder\n"
        "  none given: the retail Data directory, HWRM_RETAIL_DATA or HWRM_ROOT/Data\n"
        "\n"
        "options:\n"
        "  -o, --out DIR        where extract writes (required for extract)\n"
        "  -l, --long           list: one line per file with size and source\n"
        "  -q, --quiet          extract: print only errors and the total\n"
        "\n"
        "PATTERN is a path, a directory, or a wildcard ('*' any run incl. '/', '?' one byte), case-insensitive.\n"
        "Quote wildcards. Example:\n"
        "  hwrm_big extract -a Homeworld2.big 'leveldata/*' 'scripts/*.lua' -o /tmp/hw2\n",
        to);
}

bool ParseArgs(int argc, char** argv, Options& opt) {
    if (argc < 2) {
        return false;
    }
    opt.command = argv[1];
    for (int i = 2; i < argc; ++i) {
        std::string_view arg = argv[i];
        auto value = [&](std::string_view name) -> char const* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "hwrm_big: %.*s needs a value\n", static_cast<int>(name.size()), name.data());
                return nullptr;
            }
            return argv[++i];
        };
        if (arg == "-a" || arg == "--archive") {
            char const* v = value(arg);
            if (!v) return false;
            opt.sources.emplace_back('a', v);
        } else if (arg == "--data") {
            char const* v = value(arg);
            if (!v) return false;
            opt.sources.emplace_back('d', v);
        } else if (arg == "--loose") {
            char const* v = value(arg);
            if (!v) return false;
            opt.sources.emplace_back('l', v);
        } else if (arg == "-o" || arg == "--out") {
            char const* v = value(arg);
            if (!v) return false;
            opt.out = v;
        } else if (arg == "-l" || arg == "--long") {
            opt.long_list = true;
        } else if (arg == "-q" || arg == "--quiet") {
            opt.quiet = true;
        } else if (arg == "-h" || arg == "--help") {
            Usage(stdout);
            std::exit(0);
        } else if (arg.size() > 1 && arg[0] == '-') {
            std::fprintf(stderr, "hwrm_big: unknown option %s\n", argv[i]);
            return false;
        } else if (arg.size() > 4 && arg.substr(arg.size() - 4) == ".big") {
            // A bare archive path is a source, so `hwrm_big list Homeworld2.big 'ship/*'` reads naturally.
            opt.sources.emplace_back('a', std::string(arg));
        } else {
            opt.patterns.emplace_back(arg);
        }
    }
    return true;
}

fs::path DefaultDataDir() {
    if (char const* d = std::getenv("HWRM_RETAIL_DATA"); d && *d) {
        return d;
    }
    if (char const* r = std::getenv("HWRM_ROOT"); r && *r) {
        return fs::path(r) / "Data";
    }
    return {};
}

bool MountSources(Options const& opt, VFS& vfs) {
    auto sources = opt.sources;
    if (sources.empty()) {
        fs::path data = DefaultDataDir();
        if (data.empty()) {
            std::fputs("hwrm_big: no source given and neither HWRM_RETAIL_DATA nor HWRM_ROOT is set\n", stderr);
            return false;
        }
        sources.emplace_back('d', data);
    }
    bool ok = true;
    for (auto const& [kind, path] : sources) {
        std::string error;
        std::error_code ec;
        if (kind == 'a') {
            if (!vfs.MountArchive(path, {}, 0, &error)) {
                std::fprintf(stderr, "hwrm_big: %s: %s\n", path.string().c_str(), error.c_str());
                ok = false;
            }
        } else if (kind == 'l') {
            if (!vfs.MountDirectory(path, {}, 0, &error)) {
                std::fprintf(stderr, "hwrm_big: %s: %s\n", path.string().c_str(), error.c_str());
                ok = false;
            }
        } else {
            std::vector<fs::path> archives;
            for (auto const& entry : fs::directory_iterator(path, ec)) {
                auto ext = entry.path().extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
                if (entry.is_regular_file(ec) && ext == ".big") {
                    archives.push_back(entry.path());
                }
            }
            if (ec) {
                std::fprintf(stderr, "hwrm_big: %s: %s\n", path.string().c_str(), ec.message().c_str());
                ok = false;
                continue;
            }
            std::sort(archives.begin(), archives.end());
            if (archives.empty()) {
                std::fprintf(stderr, "hwrm_big: %s holds no .big archive\n", path.string().c_str());
                ok = false;
            }
            for (auto const& archive : archives) {
                if (!vfs.MountArchive(archive, {}, 0, &error)) {
                    std::fprintf(stderr, "hwrm_big: %s: %s\n", archive.string().c_str(), error.c_str());
                    ok = false;
                }
            }
        }
    }
    return ok;
}

// The files the patterns name, in path order, after overlay resolution.
std::vector<FileInfo> Select(VFS const& vfs, std::vector<std::string> const& patterns) {
    if (patterns.empty()) {
        return vfs.List("*");
    }
    std::vector<FileInfo> all = vfs.List("*");
    std::vector<std::string> wildcards;
    for (auto const& raw : patterns) {
        std::string pattern = raw;
        bool has_wild = pattern.find_first_of("*?") != std::string::npos;
        if (!has_wild) {
            auto norm = NormalizePath(pattern);
            if (!norm) {
                std::fprintf(stderr, "hwrm_big: ignoring unsafe path '%s'\n", raw.c_str());
                continue;
            }
            // A plain path is that file, or the directory of that name and everything below it.
            wildcards.push_back(*norm);
            wildcards.push_back(*norm + "/*");
        } else {
            std::string lowered = pattern;
            std::replace(lowered.begin(), lowered.end(), '\\', '/');
            std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            wildcards.push_back(lowered);
        }
    }
    std::vector<FileInfo> out;
    for (auto& file : all) {
        for (auto const& w : wildcards) {
            if (WildcardMatch(w, file.path)) {
                out.push_back(std::move(file));
                break;
            }
        }
    }
    return out;
}

int List(Options const& opt, VFS const& vfs) {
    auto files = Select(vfs, opt.patterns);
    for (auto const& f : files) {
        if (opt.long_list) {
            std::printf("%12llu %c %s  [%s]\n", static_cast<unsigned long long>(f.size), f.compressed ? 'z' : ' ',
                        f.path.c_str(), f.source.c_str());
        } else {
            std::printf("%s\n", f.path.c_str());
        }
    }
    std::fprintf(stderr, "%zu file(s)\n", files.size());
    return files.empty() ? 1 : 0;
}

int Extract(Options const& opt, VFS const& vfs) {
    if (opt.out.empty()) {
        std::fputs("hwrm_big: extract needs -o DIR\n", stderr);
        return 2;
    }
    auto files = Select(vfs, opt.patterns);
    if (files.empty()) {
        std::fputs("hwrm_big: nothing matches\n", stderr);
        return 1;
    }
    std::uint64_t bytes = 0;
    std::size_t failed = 0;
    std::vector<char> buffer(1 << 20);
    for (auto const& f : files) {
        // VFS paths are normalized and never hold "..", so the join stays below the output directory.
        fs::path dest = opt.out / fs::path(f.path);
        std::error_code ec;
        fs::create_directories(dest.parent_path(), ec);
        std::string error;
        auto stream = vfs.Open(f.path, &error);
        if (ec || !stream) {
            std::fprintf(stderr, "hwrm_big: %s: %s\n", f.path.c_str(), ec ? ec.message().c_str() : error.c_str());
            ++failed;
            continue;
        }
        std::ofstream file(dest, std::ios::binary | std::ios::trunc);
        std::uint64_t written = 0;
        while (file) {
            std::uint64_t n = stream->Read(buffer.data(), buffer.size());
            if (n == 0) {
                break;
            }
            file.write(buffer.data(), static_cast<std::streamsize>(n));
            written += n;
        }
        file.close();
        if (!file || !stream->Good() || written != f.size) {
            std::fprintf(stderr, "hwrm_big: %s: wrote %llu of %llu bytes (%s)\n", f.path.c_str(),
                         static_cast<unsigned long long>(written), static_cast<unsigned long long>(f.size),
                         stream->LastError().empty() ? "write failed" : stream->LastError().c_str());
            ++failed;
            continue;
        }
        bytes += written;
        if (!opt.quiet) {
            std::printf("%s\n", f.path.c_str());
        }
    }
    std::fprintf(stderr, "%zu of %zu file(s), %llu bytes -> %s%s\n", files.size() - failed, files.size(),
                 static_cast<unsigned long long>(bytes), opt.out.string().c_str(),
                 failed ? "  (some failed)" : "");
    return failed ? 1 : 0;
}

int Cat(Options const& opt, VFS const& vfs) {
    if (opt.patterns.size() != 1) {
        std::fputs("hwrm_big: cat takes exactly one path\n", stderr);
        return 2;
    }
    std::string error;
    auto stream = vfs.Open(opt.patterns[0], &error);
    if (!stream) {
        std::fprintf(stderr, "hwrm_big: %s: %s\n", opt.patterns[0].c_str(), error.c_str());
        return 1;
    }
    std::vector<char> buffer(1 << 20);
    for (;;) {
        std::uint64_t n = stream->Read(buffer.data(), buffer.size());
        if (n == 0) {
            break;
        }
        if (std::fwrite(buffer.data(), 1, n, stdout) != n) {
            return 1;
        }
    }
    return stream->Good() ? 0 : 1;
}

int Info(Options const& opt) {
    std::vector<fs::path> archives;
    for (auto const& [kind, path] : opt.sources) {
        if (kind == 'a') {
            archives.push_back(path);
        } else if (kind == 'd') {
            std::error_code ec;
            for (auto const& entry : fs::directory_iterator(path, ec)) {
                if (entry.path().extension() == ".big") archives.push_back(entry.path());
            }
        }
    }
    if (archives.empty()) {
        fs::path data = DefaultDataDir();
        std::error_code ec;
        if (!data.empty()) {
            for (auto const& entry : fs::directory_iterator(data, ec)) {
                if (entry.path().extension() == ".big") archives.push_back(entry.path());
            }
        }
    }
    std::sort(archives.begin(), archives.end());
    int status = 0;
    for (auto const& path : archives) {
        std::string error;
        auto archive = BigArchive::Open(path, {}, &error);
        if (!archive) {
            std::printf("%s: %s\n", path.filename().string().c_str(), error.c_str());
            status = 1;
            continue;
        }
        std::uint64_t compressed = 0;
        for (auto const& e : archive->Entries()) {
            compressed += e.compressed() ? 1 : 0;
        }
        std::printf("%s: version %u, %zu files (%llu compressed), %llu bytes, index hash %s%s\n",
                    path.filename().string().c_str(), archive->Version(), archive->Entries().size(),
                    static_cast<unsigned long long>(compressed), static_cast<unsigned long long>(archive->FileSize()),
                    archive->RootHashVerified() ? "verified" : "NOT verified",
                    archive->HasKeyStream() ? ", key block" : "");
    }
    return status;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!ParseArgs(argc, argv, opt)) {
        Usage(stderr);
        return 2;
    }
    if (opt.command == "info") {
        return Info(opt);
    }
    if (opt.command != "list" && opt.command != "extract" && opt.command != "cat") {
        std::fprintf(stderr, "hwrm_big: unknown command '%s'\n", opt.command.c_str());
        Usage(stderr);
        return 2;
    }
    VFS vfs;
    if (!MountSources(opt, vfs)) {
        return 1;
    }
    if (opt.command == "list") return List(opt, vfs);
    if (opt.command == "extract") return Extract(opt, vfs);
    return Cat(opt, vfs);
}
