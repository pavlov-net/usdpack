#pragma once

#include "pack.h"

// Throws std::runtime_error unless `result` holds the same scene as `source`.
//
// Every spec and field outside the vertex data of the `packed` meshes must be equal. For the packed
// meshes, the indices are expanded on both sides and each triangle corner's values are compared.
// Positions, normals and UVs must match byte for byte.
void VerifyLayer(const pxr::SdfLayerRefPtr& source, const pxr::SdfLayerRefPtr& result,
                 const std::vector<PackedMesh>& packed);
