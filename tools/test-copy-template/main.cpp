#include "copy_and_verify.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace
{
namespace fs = std::filesystem;

struct Options
{
    fs::path manifest;
    fs::path destination;
    fs::path log;
};

void setPath(fs::path &destination, std::wstring_view value)
{
    const fs::path path(value);
    if (!destination.empty() || !path.is_absolute())
        throw std::runtime_error("Each path option requires one absolute path.");
    destination = path;
}

Options parseOptions(int argc, wchar_t **argv)
{
    constexpr std::wstring_view manifest = L"/srcfile_w=";
    constexpr std::wstring_view destination = L"/to=";
    constexpr std::wstring_view log = L"/logfile=";
    constexpr std::array<std::wstring_view, 13> compatibleFlags{
        L"/no_ui", L"/force_close", L"/bufsize=64", L"/force_start=2", L"/speed=full",
        L"/acl=FALSE", L"/stream=FALSE", L"/linkdest=FALSE", L"/recreate=FALSE", L"/postproc=FALSE",
        L"/log", L"/utf8", L"/filelog=FALSE"
    };
    Options options;
    bool forceCopy = false;
    bool verify = false;
    for (int index = 1; index < argc; ++index) {
        const std::wstring_view argument(argv[index]);
        if (argument.substr(0, manifest.size()) == manifest)
            setPath(options.manifest, argument.substr(manifest.size()));
        else if (argument.substr(0, destination.size()) == destination)
            setPath(options.destination, argument.substr(destination.size()));
        else if (argument.substr(0, log.size()) == log)
            setPath(options.log, argument.substr(log.size()));
        else if (argument == L"/cmd=force_copy")
            forceCopy = true;
        else if (argument == L"/verify=TRUE")
            verify = true;
        else if (std::find(compatibleFlags.begin(), compatibleFlags.end(), argument) == compatibleFlags.end())
            throw std::runtime_error("Unsupported argument: " + fs::path(argument).u8string());
    }
    if (options.manifest.empty() || options.destination.empty() || options.log.empty() || !forceCopy || !verify)
        throw std::runtime_error("Expected /srcfile_w=, /to=, /logfile=, /cmd=force_copy and /verify=TRUE.");
    if (!fs::is_directory(options.destination))
        throw std::runtime_error("The destination must be an existing staging directory.");
    if (fs::exists(options.log) && fs::equivalent(options.log, options.manifest))
        throw std::runtime_error("The log path must be separate from the manifest.");
    return options;
}

std::vector<fs::path> readManifest(const fs::path &path)
{
    static_assert(sizeof(wchar_t) == 2, "The manifest contains UTF-16LE paths.");
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Could not read the source manifest.");
    const std::vector<unsigned char> bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    if (input.bad() || bytes.size() < 2 || bytes.size() % 2 || bytes[0] != 0xff || bytes[1] != 0xfe)
        throw std::runtime_error("The source manifest must be UTF-16LE with a BOM.");

    std::wstring text;
    text.reserve((bytes.size() - 2) / 2);
    // 逐字节组合 UTF-16LE，保留原始宽字符路径和路径中合法的空格。
    for (std::size_t offset = 2; offset < bytes.size(); offset += 2)
        text.push_back(static_cast<wchar_t>(bytes[offset] | (bytes[offset + 1] << 8)));

    std::vector<fs::path> sources;
    std::size_t offset = 0;
    while (offset < text.size()) {
        const std::size_t end = text.find(L"\r\n", offset);
        if (end == std::wstring::npos)
            throw std::runtime_error("Each manifest entry must end with CRLF.");
        const auto line = std::wstring_view(text).substr(offset, end - offset);
        if (line.empty() || line.find(L'\0') != std::wstring_view::npos || line.find_first_of(L"\r\n") != std::wstring_view::npos)
            throw std::runtime_error("Invalid source entry in the manifest.");
        const fs::path source(line);
        if (!source.is_absolute() || !fs::is_regular_file(source) || source.filename().native().find(L':') != std::wstring::npos)
            throw std::runtime_error("The manifest entry must name an absolute regular file: " + source.u8string());
        sources.push_back(source);
        offset = end + 2;
    }
    if (sources.empty())
        throw std::runtime_error("The source manifest is empty.");
    return sources;
}
}

int wmain(int argc, wchar_t **argv)
{
    std::ofstream log;
    try {
        const Options options = parseOptions(argc, argv);
        log.open(options.log, std::ios::binary | std::ios::app);
        if (!log)
            throw std::runtime_error("Could not write the requested UTF-8 log.");
        const auto sources = readManifest(options.manifest);
        for (const fs::path &source : sources) {
            log << "Copy and verify: " << source.u8string() << "\r\n";
            const fs::path output = options.destination / source.filename();
            copyAndVerify(source, output);
            if (!fs::is_regular_file(output) || fs::is_symlink(output))
                throw std::runtime_error("Verified output is missing: " + output.u8string());
        }
        log << "Verified files: " << sources.size() << "\r\n";
        log.close();
        if (!log)
            throw std::runtime_error("Could not finish writing the requested UTF-8 log.");
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        if (log.is_open())
            log << "Error: " << error.what() << "\r\n";
        std::cerr << "Error: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
