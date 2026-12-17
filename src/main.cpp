#include "pack.h"
#include "verify.h"

#include "pxr/base/tf/errorMark.h"
#include "pxr/base/tf/pathUtils.h"
#include "pxr/usd/sdf/fileFormat.h"
#include "pxr/usd/usdUtils/dependencies.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <stdexcept>

namespace fs = std::filesystem;
PXR_NAMESPACE_USING_DIRECTIVE

namespace {

// A file next to the output that disappears unless it is moved into place.
struct TemporaryFile {
    fs::path path;
    explicit TemporaryFile(const fs::path& output) {
        char suffix[32];
        std::snprintf(suffix, sizeof(suffix), ".%08x.tmp.usdc", std::random_device{}());
        path = output;
        path.replace_extension(suffix);
    }
    ~TemporaryFile() {
        std::error_code ignored;
        fs::remove(path, ignored);
    }
};

double Mebibytes(uintmax_t bytes) { return static_cast<double>(bytes) / (1 << 20); }

// Relative paths keep their text, so they resolve from wherever the output lives.
size_t CountRelativeAssets(const std::string& file) {
    std::vector<std::string> sublayers, references, payloads;
    UsdUtilsExtractExternalReferences(file, &sublayers, &references, &payloads);
    size_t count = 0;
    for (const auto* paths : {&sublayers, &references, &payloads}) {
        count += std::count_if(paths->begin(), paths->end(), [](const std::string& path) {
            return TfIsRelativePath(path) && path.find("://") == std::string::npos;
        });
    }
    return count;
}

void PrintReport(const PackReport& report, bool verbose) {
    size_t triangles = 0, before = 0, after = 0;
    for (const PackedMesh& mesh : report.packed) {
        triangles += mesh.triangles;
        before += mesh.oldVertices;
        after += mesh.newVertices;
        if (verbose) {
            std::printf("%s: %zu triangles, %zu -> %zu vertices\n", mesh.path.GetText(),
                        mesh.triangles, mesh.oldVertices, mesh.newVertices);
        }
    }
    for (const SkippedMesh& mesh : report.skipped) {
        std::printf("untouched %s: %s\n", mesh.path.GetText(), mesh.reason.c_str());
    }
    std::printf("packed %zu of %zu meshes: %zu triangles, %zu -> %zu vertices\n",
                report.packed.size(), report.packed.size() + report.skipped.size(), triangles,
                before, after);
}

void Run(const fs::path& input, const fs::path& output, bool verbose) {
    if (!fs::is_regular_file(input)) {
        throw std::runtime_error("no such file");
    }
    if (output.extension() != ".usdc") {
        throw std::runtime_error("the output needs a .usdc extension");
    }
    if (fs::exists(output) && fs::equivalent(input, output)) {
        throw std::runtime_error("the input and the output are the same file");
    }
    const fs::path folder = fs::absolute(output).parent_path();
    fs::create_directories(folder);

    const std::string inputPath = fs::absolute(input).generic_string();
    size_t relativeAssets = 0;
    TfErrorMark errors;
    const TemporaryFile temporary(fs::absolute(output));
    {
        const SdfLayerRefPtr source = SdfLayer::FindOrOpen(inputPath);
        if (!source) {
            throw std::runtime_error("cannot read it");
        }
        if (source->GetFileFormat()->IsPackage()) {
            throw std::runtime_error("unpack the .usdz and pass its root layer");
        }
        const SdfLayerRefPtr layer = SdfLayer::CreateAnonymous(".usdc");
        layer->TransferContent(source);
        const PackReport report = PackLayer(layer);
        if (!layer->Export(temporary.path.generic_string()) || !errors.IsClean()) {
            throw std::runtime_error("cannot write " + temporary.path.string());
        }
        const SdfLayerRefPtr written = SdfLayer::FindOrOpen(temporary.path.generic_string());
        if (!written) {
            throw std::runtime_error("cannot reopen " + temporary.path.string());
        }
        VerifyLayer(source, written, report.packed);
        if (!errors.IsClean()) {
            throw std::runtime_error("OpenUSD reported errors");
        }
        PrintReport(report, verbose);
        if (!fs::equivalent(fs::path(inputPath).parent_path(), folder)) {
            relativeAssets = CountRelativeAssets(inputPath);  // Finds `source` already open.
        }
    }  // Windows cannot replace files that a layer still maps.
    fs::rename(temporary.path, output);

    const uintmax_t before = fs::file_size(input);
    const uintmax_t after = fs::file_size(output);
    std::printf("verified %s: %.2f -> %.2f MiB (%+.1f%%)\n", output.string().c_str(),
                Mebibytes(before), Mebibytes(after),
                (static_cast<double>(after) / static_cast<double>(before) - 1) * 100);
    if (relativeAssets) {
        std::printf("note: %zu relative asset path(s) now resolve from %s\n", relativeAssets,
                    folder.string().c_str());
    }
}

constexpr char kUsage[] =
    "Usage: usdpack [options] -i input -o output\n"
    "\n"
    "Basics:\n"
    "\t-i file: input layer to process, .usdc/.usda/.usd (the -i is optional)\n"
    "\t-o file: output file path, .usdc (replaced if it exists)\n"
    "\n"
    "Miscellaneous:\n"
    "\t-v: verbose output (when used with other options)\n"
    "\t-v: print version (when used without other options)\n"
    "\t-h: display this help and exit\n";

}  // namespace

int main(int argc, char** argv) {
    std::string input, output;
    bool verbose = false;
    if (argc == 2 && !std::strcmp(argv[1], "-v")) {
        std::printf("usdpack %s (OpenUSD %d.%d, meshoptimizer %s)\n", USDPACK_VERSION,
                    PXR_MINOR_VERSION, PXR_PATCH_VERSION, USDPACK_MESHOPT_VERSION);
        return 0;
    }
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            std::fputs(kUsage, stdout);
            return 0;
        } else if (arg == "-v") {
            verbose = true;
        } else if ((arg == "-i" || arg == "-o") && i + 1 < argc) {
            (arg == "-i" ? input : output) = argv[++i];
        } else if (arg[0] != '-' && input.empty()) {
            input = arg;
        } else {
            std::fprintf(stderr, "Unrecognized option %s\n", arg.c_str());
            return 1;
        }
    }
    if (input.empty() || output.empty()) {
        std::fputs(kUsage, stderr);
        return 1;
    }
    try {
        Run(input, output, verbose);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Error: %s: %s\n", input.c_str(), error.what());
        return 2;
    }
    return 0;
}
