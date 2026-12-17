#pragma once

#include "pxr/pxr.h"
#include "pxr/usd/sdf/layer.h"
#include "pxr/usd/sdf/path.h"

#include <cstddef>
#include <string>
#include <vector>

struct PackedMesh {
    pxr::SdfPath path;
    size_t triangles;
    size_t oldVertices;
    size_t newVertices;
};

struct SkippedMesh {
    pxr::SdfPath path;
    std::string reason;
};

struct PackReport {
    std::vector<PackedMesh> packed;
    std::vector<SkippedMesh> skipped;
};

// Rewrites every supported mesh of `layer` in place and leaves all other meshes as they are.
//
// Vertices that are equal in every attribute become one, unused ones go away and the rest move into
// first-use order. UVs and normals are deduplicated by their exact bits and become indexed primvars
// where that takes fewer bytes in a .usdc file. The order of faces, the order of the corners within
// them and the values at each corner never change.
PackReport PackLayer(const pxr::SdfLayerHandle& layer);
