# usdpack

Makes the triangle meshes in an OpenUSD layer smaller without changing what they look like. The name and the command line follow [gltfpack](https://github.com/zeux/meshoptimizer/tree/master/gltf). The output is plain `.usdc` that any OpenUSD build and `orr_cook` read without a plugin.

```sh
usdpack -i Scenery.usdc -o packed/Scenery.usdc
```

```
packed 48 of 48 meshes: 2599278 triangles, 2606338 -> 2606338 vertices
verified packed/Scenery.usdc: 101.88 -> 47.31 MiB (-53.6%)
```

## What it does

For every static triangle mesh with `subdivisionScheme = "none"`, usdpack

- welds vertices whose values are bit for bit the same in every attribute and drops points that no face uses
- puts vertices in first-use order with `meshopt_optimizeVertexFetchRemap` and applies the remap to every per-vertex attribute
- deduplicates UVs and normals by their exact bits and stores them as indexed primvars, such as `primvars:st` and `primvars:normals`, when the compressed result is smaller

Triangles, their order and their winding stay as they are. So do prim paths, transforms, materials and everything else in the layer. Nothing is quantized, simplified or merged across meshes.

Before the output appears, usdpack reopens it from disk and compares it to the input. Positions, normals and UVs have to match byte for byte at every triangle corner. All other prims and properties have to be equal. If anything differs, usdpack fails and leaves an existing output file alone.

## What it leaves alone

Other meshes are copied unchanged, each with a line that says why:

- faces that are not triangles, or a subdivision scheme other than `none`
- animated or connected vertex data, blend shapes, and subsets that select points or edges
- meshes authored inside a variant
- meshes that references, payloads or value clips to other files can add opinions to
- meshes whose vertex data another prim of the layer overrides through inherits, specializes or internal references
- every mesh of a layer with sublayers or relocates
- array attributes that usdpack does not know, since they might refer to vertices by index

usdpack reads one layer and does not look at the layers that use it. If another file overrides points or per-vertex primvars of a packed mesh, those overrides no longer fit.

Asset paths keep their text. If you write to another folder, relative texture paths resolve from there, and usdpack prints a note.

## Download

Each [release](https://github.com/pavlov-net/usdpack/releases) has a folder to unpack anywhere: `usdpack-windows-x64.zip`, `usdpack-linux-x64.tar.gz` and `usdpack-macos-arm64.tar.gz`, each with a `.sha256`. The Windows binaries are signed. The macOS ones are not, so a copy downloaded with a browser needs `xattr -dr com.apple.quarantine usdpack` first. The licenses of OpenUSD, oneTBB and meshoptimizer are in `licenses`.

## Options

| Option | |
| --- | --- |
| `-i file` | Input layer, `.usdc`, `.usda` or `.usd`. The `-i` is optional. |
| `-o file` | Output `.usdc`. Replaced if it exists. |
| `-v` | List every packed mesh. On its own, print the version. |
| `-h` | Show the options. |

The exit code is 0 on success, 1 for a wrong command line and 2 if the layer could not be packed. Meshes that were left alone are not an error.

## Build

You need CMake 3.26 or newer, Git and a C++17 compiler. The first two commands build pinned versions of oneTBB and OpenUSD into `build/sdk`, which takes a while but only happens once. To use an OpenUSD you already have, skip them and set `CMAKE_PREFIX_PATH`.

```sh
cmake -S deps -B build/deps
cmake --build build/deps --config Release
cmake -S . -B build/main
cmake --build build/main --config Release
ctest --test-dir build/main -C Release --output-on-failure
```

This puts a self-contained folder into `dist` that you can copy anywhere:

```sh
cmake --install build/main --config Release --prefix dist
```

Renovate proposes OpenUSD and meshoptimizer updates and Dependabot updates the GitHub Actions. Release Drafter keeps a draft of the next release and sets `VERSION` in `CMakeLists.txt` to match. Publishing the draft builds, signs and attaches the archives.

## License

usdpack is MIT licensed; see [LICENSE](LICENSE). Its releases include OpenUSD (Tomorrow Open Source Technology License 1.0, based on Apache 2.0), oneTBB (Apache 2.0) and meshoptimizer (MIT), whose licenses are in each release's `licenses` folder.
