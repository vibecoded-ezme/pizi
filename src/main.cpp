#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "common.hpp"
#include "cpu_topology.hpp"
#include "pizi_version.h"
#include "zip_read.hpp"
#include "zip_write.hpp"

#if defined(_WIN32)
    #include <fcntl.h>
    #include <io.h>
#endif

#if defined(PIZI_HAS_PTHREAD_SETATTR_DEFAULT_NP)
    #include <pthread.h>
#endif

namespace
{
struct Options
{
    std::string command;
    std::string archive;
    std::vector<std::string> inputs;
    int level{ 6 };
    size_t threads{ 0 };
    size_t chunkKiB{ 512 };
    bool verbose{ false };
    bool force{ false };
    bool help{ false };
    bool version{ false };
    bool showCpus{ false };
    pizi::Method method{ pizi::Method::Auto };
    std::string destination{ "." };
};

void
print_usage()
{
    std::fputs(
        "pizi " PIZI_VERSION " - parallel ZIP implementation using independent chunks\n"
        "\n"
        "Usage:\n"
        "  pizi a [options] archive.zip path...\n"
        "  pizi x [options] archive.zip [path...]\n"
        "  pizi l [options] archive.zip [path...]\n"
        "  pizi t [options] archive.zip [path...]\n"
        "\n"
        "Commands:\n"
        "  a, add      Create an archive\n"
        "  x, extract  Extract entries (current directory by default)\n"
        "  l, list     List entries and chunk information\n"
        "  t, test     Test archive integrity\n"
        "\n"
        "Options:\n"
        "  -0 .. -9       Compression level (0 = store, 1..9 = deflate)\n"
        "  -p N           Worker threads (0 = auto, default)\n"
        "  -b N           Chunk size in KiB for parallel DEFLATE (default 512)\n"
        "  -m METHOD      Compression method: store, deflate, auto (default auto)\n"
        "  -C DIR         Extraction directory (default .)\n"
        "  -f             Overwrite existing files\n"
        "  -v, --verbose  Per-entry progress for a, x, and t\n"
        "  --cpus         Print detected CPU topology and exit\n"
        "  -h, --help     Show this help\n"
        "  -V, --version  Show version\n"
        "\n"
        "Examples:\n"
        "  pizi a -6 -p 12 archive.zip files/\n"
        "  pizi x archive.zip\n"
        "  pizi t archive.zip\n",
        stdout);
}

void
configure_thread_stack()
{
#if defined(PIZI_HAS_PTHREAD_SETATTR_DEFAULT_NP)
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) == 0) {
        (void)pthread_attr_setstacksize(&attributes, 8U << 20);
        (void)pthread_setattr_default_np(&attributes);
        pthread_attr_destroy(&attributes);
    }
#endif
}

void
set_binary_stdio()
{
#if defined(_WIN32)
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
#endif
}

bool
parse_size(const char* text, size_t& value)
{
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0') {
        return false;
    }
    value = static_cast<size_t>(parsed);
    return true;
}

bool
parse_options(int argc, char** argv, Options& options)
{
    int index = 1;
    if (index >= argc) {
        options.help = true;
        return true;
    }
    std::string command = argv[index++];
    if (command == "-h" || command == "--help") {
        options.help = true;
        return true;
    }
    if (command == "-V" || command == "--version") {
        options.version = true;
        return true;
    }
    if (command == "--cpus") {
        options.showCpus = true;
        return true;
    }
    if (command == "a" || command == "add") {
        options.command = "a";
    } else if (command == "x" || command == "extract") {
        options.command = "x";
    } else if (command == "l" || command == "list") {
        options.command = "l";
    } else if (command == "t" || command == "test") {
        options.command = "t";
    } else {
        std::fprintf(stderr, "pizi: unknown command '%s'\n", command.c_str());
        return false;
    }

    bool endOfOptions = false;
    for (; index < argc; ++index) {
        const std::string arg = argv[index];
        if (!endOfOptions && arg == "--") {
            endOfOptions = true;
            continue;
        }
        if (!endOfOptions && arg.size() == 2 && arg[0] == '-' && arg[1] >= '0' && arg[1] <= '9') {
            options.level = arg[1] - '0';
            continue;
        }
        if (!endOfOptions && (arg == "-p" || arg == "--threads")) {
            if (++index >= argc || !parse_size(argv[index], options.threads)) {
                std::fprintf(stderr, "pizi: -p needs a non-negative integer\n");
                return false;
            }
            if (options.threads > 64) {
                options.threads = 64;
            }
            continue;
        }
        if (!endOfOptions && (arg == "-b" || arg == "--block-size")) {
            if (++index >= argc || !parse_size(argv[index], options.chunkKiB) || options.chunkKiB == 0) {
                std::fprintf(stderr, "pizi: -b needs a positive integer (KiB)\n");
                return false;
            }
            if (options.chunkKiB > (128U << 10)) {
                options.chunkKiB = 128U << 10;
            }
            continue;
        }
        if (!endOfOptions && (arg == "-v" || arg == "--verbose")) {
            options.verbose = true;
            continue;
        }
        if (!endOfOptions && (arg == "-f" || arg == "--force")) {
            options.force = true;
            continue;
        }
        if (!endOfOptions && (arg == "-m" || arg == "--method")) {
            if (++index >= argc) {
                std::fprintf(stderr, "pizi: -m needs store, deflate, or auto\n");
                return false;
            }
            const std::string method = argv[index];
            if (method == "store") {
                options.method = pizi::Method::Store;
            } else if (method == "deflate") {
                options.method = pizi::Method::Deflate;
            } else if (method == "auto") {
                options.method = pizi::Method::Auto;
            } else {
                std::fprintf(stderr, "pizi: unknown method '%s'\n", method.c_str());
                return false;
            }
            continue;
        }
        if (!endOfOptions && (arg == "-C" || arg == "--directory")) {
            if (++index >= argc) {
                std::fprintf(stderr, "pizi: -C needs a directory\n");
                return false;
            }
            options.destination = argv[index];
            continue;
        }
        if (!endOfOptions && (arg == "-h" || arg == "--help")) {
            options.help = true;
            return true;
        }
        if (!endOfOptions && (arg == "-V" || arg == "--version")) {
            options.version = true;
            return true;
        }
        if (!endOfOptions && !arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "pizi: unknown option '%s'\n", arg.c_str());
            return false;
        }
        if (options.archive.empty()) {
            options.archive = arg;
        } else {
            options.inputs.push_back(arg);
        }
    }
    return true;
}

std::string
format_size(uint64_t bytes)
{
    if ((bytes >= (1ULL << 20)) && (bytes % (1ULL << 20)) == 0) {
        return std::to_string(bytes >> 20) + " MiB";
    }
    if ((bytes >= 1024) && (bytes % 1024) == 0) {
        return std::to_string(bytes >> 10) + " KiB";
    }
    return std::to_string(bytes) + " B";
}

void
list_archive(const pizi::ZipReader& reader, const std::vector<std::string>& filters)
{
    // Column order follows `unzip -v`: Length, Method, Size, Cmpr, Date, Time,
    // CRC-32, Name.
    std::printf("%8s  %-7s  %7s  %4s  %-10s  %-8s  %-8s  %s\n",
                "Length", "Method", "Size", "Cmpr", "Date", "Time",
                "CRC-32", "Name");
    std::printf("%8s  %-7s  %7s  %4s  %-10s  %-8s  %-8s  %s\n",
                "--------", "-------", "-------", "----", "----------",
                "--------", "--------", "----");
    uint64_t count = 0;
    uint64_t totalUncompressed = 0;
    uint64_t totalCompressed = 0;
    uint64_t independentEntries = 0;
    std::vector<uint64_t> chunkSizes;
    for (const auto& entry : reader.entries()) {
        if (!pizi::ZipReader::matches(entry, filters)) {
            continue;
        }
        ++count;
        totalUncompressed += entry.uncompressedSize;
        totalCompressed += entry.compressedSize;
        if (entry.independent && entry.chunkSize != 0) {
            ++independentEntries;
            if (std::find(chunkSizes.begin(), chunkSizes.end(), entry.chunkSize)
                == chunkSizes.end()) {
                chunkSizes.push_back(entry.chunkSize);
            }
        }
        std::tm tm{};
        const auto value = static_cast<std::time_t>(entry.mtime);
#if defined(_WIN32)
        localtime_s(&tm, &value);
#else
        localtime_r(&value, &tm);
#endif
        char date[16];
        char time[16];
        std::strftime(date, sizeof(date), "%Y-%m-%d", &tm);
        std::strftime(time, sizeof(time), "%H:%M:%S", &tm);
        const char* method = entry.method == 0
            ? "Stored"
            : (entry.method == 8 ? "Deflate" : "????");
        int64_t percent = 0;
        if (entry.uncompressedSize != 0) {
            const double ratio = 100.0 * (1.0
                - static_cast<double>(entry.compressedSize)
                    / static_cast<double>(entry.uncompressedSize));
            percent = static_cast<int64_t>(ratio >= 0.0 ? ratio + 0.5 : ratio - 0.5);
        }
        const bool slash = !entry.name.empty() && entry.name.back() == '/';
        const std::string displayName = pizi::printable_name(entry.name);
        std::printf("%8llu  %-7s  %7llu  %3lld%%  %-10s  %-8s  %08x  %s%s\n",
                    static_cast<unsigned long long>(entry.uncompressedSize),
                    method,
                    static_cast<unsigned long long>(entry.compressedSize),
                    static_cast<long long>(percent),
                    date, time, entry.crc, displayName.c_str(),
                    (entry.isDirectory && !slash) ? "/" : "");
    }
    std::printf("%llu %s, %llu -> %llu bytes\n",
                static_cast<unsigned long long>(count),
                count == 1 ? "entry" : "entries",
                static_cast<unsigned long long>(totalUncompressed),
                static_cast<unsigned long long>(totalCompressed));
    if (chunkSizes.empty()) {
        std::printf("independent chunks: none\n");
    } else {
        std::sort(chunkSizes.begin(), chunkSizes.end());
        std::string sizes;
        for (size_t i = 0; i < chunkSizes.size(); ++i) {
            if (i != 0) {
                sizes += ", ";
            }
            sizes += format_size(chunkSizes[i]);
        }
        std::printf("independent chunks: %s (%llu %s)\n",
                    sizes.c_str(),
                    static_cast<unsigned long long>(independentEntries),
                    independentEntries == 1 ? "entry" : "entries");
    }
}

}  // namespace

int
main(int argc, char** argv)
{
    set_binary_stdio();
    configure_thread_stack();

    Options options;
    if (!parse_options(argc, argv, options)) {
        return 2;
    }
    if (options.help) {
        print_usage();
        return 0;
    }
    if (options.version) {
        std::printf("pizi %s\n", PIZI_VERSION);
        return 0;
    }
    if (options.showCpus) {
        pizi::print_cpu_topology(stdout);
        return 0;
    }
    if (options.archive.empty()) {
        std::fprintf(stderr, "pizi: missing archive path\n");
        return 2;
    }

    try {
        if (options.command == "a") {
            if (options.inputs.empty()) {
                std::fprintf(stderr, "pizi: no input files\n");
                return 2;
            }
            pizi::WriteOptions writeOptions;
            writeOptions.level = options.level;
            writeOptions.threads = options.threads;
            writeOptions.chunkSize = options.chunkKiB * 1024;
            writeOptions.method = options.method;
            writeOptions.force = options.force;
            writeOptions.verbose = options.verbose;
            pizi::ZipWriter writer(options.archive, writeOptions);
            std::vector<pizi::fs::path> paths;
            paths.reserve(options.inputs.size());
            for (const auto& input : options.inputs) {
                paths.emplace_back(input);
            }
            writer.add_paths(paths);
            writer.finish();
            if (options.verbose) {
                std::fprintf(stderr, "created %s\n", options.archive.c_str());
            }
            return 0;
        }

        pizi::ZipReader reader(options.archive);
        if (options.command == "l") {
            list_archive(reader, options.inputs);
            return 0;
        }

        pizi::ReadOptions readOptions;
        readOptions.threads = options.threads;
        readOptions.chunkSize = options.chunkKiB * 1024;
        readOptions.force = options.force;
        readOptions.verbose = options.verbose;

        if (options.command == "t") {
            reader.extract(options.inputs, pizi::fs::path("."), readOptions, true);
            std::printf("OK: %s\n", options.archive.c_str());
            return 0;
        }

        reader.extract(options.inputs, pizi::fs::path(options.destination), readOptions, false);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "pizi: %s\n", error.what());
        return 1;
    }
}
