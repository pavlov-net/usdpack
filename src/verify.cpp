// Deliberately shares no code with pack.cpp: it reads both files the way any OpenUSD client would.
#include "verify.h"
#include "value_types.h"

#include "pxr/base/tf/stringUtils.h"
#include "pxr/usd/sdf/schema.h"
#include "pxr/usd/usd/stage.h"
#include "pxr/usd/usdGeom/mesh.h"
#include "pxr/usd/usdGeom/primvarsAPI.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>
#include <type_traits>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {

[[noreturn]] void Fail(const std::string& message) {
    throw std::runtime_error("verification failed: " + message);
}

// Equality, except that a NaN equals one with the same bits. It ignores the sign of zeros because any
// save as .usdc may: it stores integral scalars as integers and equal arrays only once.
template <class T>
bool Same(const T& a, const T& b) {
    if constexpr (std::is_trivially_copyable_v<T>) {
        return a == b || std::memcmp(&a, &b, sizeof(T)) == 0;
    } else {
        return a == b;
    }
}

// What triangle corners have to pass: positions, normals and UVs keep their exact bits.
template <class T>
bool SameAtCorner(const T& a, const T& b) {
    if constexpr (GfIsGfVec<T>::value) {
        return std::memcmp(&a, &b, sizeof(T)) == 0;
    } else {
        return Same(a, b);
    }
}

template <class Map>
bool SameEntries(const Map& a, const Map& b);

bool SameValue(const VtValue& a, const VtValue& b) {
    if (a.GetType() != b.GetType()) {
        return false;
    }
    return VtVisitValue(a, [&](const auto& left) -> bool {
        using T = std::decay_t<decltype(left)>;
        if constexpr (VtIsArray<T>::value) {
            const T& right = b.UncheckedGet<T>();
            if (left.size() != right.size()) {
                return false;
            }
            for (size_t i = 0; i < left.size(); ++i) {
                if (!Same(left.cdata()[i], right.cdata()[i])) {
                    return false;
                }
            }
            return true;
        } else if constexpr (std::is_same_v<T, VtValue>) {
            if (a.IsHolding<SdfTimeSampleMap>()) {
                return SameEntries(a.UncheckedGet<SdfTimeSampleMap>(),
                                   b.UncheckedGet<SdfTimeSampleMap>());
            }
            if (a.IsHolding<VtDictionary>()) {
                return SameEntries(a.UncheckedGet<VtDictionary>(), b.UncheckedGet<VtDictionary>());
            }
            return a == b;
        } else {
            return Same(left, b.UncheckedGet<T>());
        }
    });
}

template <class Map>
bool SameEntries(const Map& a, const Map& b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](const auto& left, const auto& right) {
               return left.first == right.first && SameValue(left.second, right.second);
           });
}

// ---- Everything but vertex data -----------------------------------------------------------------

bool IsPerVertex(const TfToken& interpolation) {
    return interpolation == UsdGeomTokens->vertex || interpolation == UsdGeomTokens->varying;
}

bool IsPerCorner(const TfToken& interpolation) {
    return IsPerVertex(interpolation) || interpolation == UsdGeomTokens->faceVarying;
}

bool RunsOverVertices(const SdfLayerHandle& layer, const SdfPath& prim, std::string name) {
    if (name == "points" || name == "faceVertexIndices" || name == "normals" ||
        name == "velocities" || name == "accelerations") {
        return true;
    }
    const std::string suffix = ":indices";
    if (TfStringEndsWith(name, suffix)) {
        name.resize(name.size() - suffix.size());
    }
    return TfStringStartsWith(name, "primvars:") &&
           IsPerCorner(layer->GetFieldAs<TfToken>(prim.AppendProperty(TfToken(name)),
                                                  UsdGeomTokens->interpolation));
}

// Leaves out the targets of relationships and connections. A .usdc layer derives those from the
// targetPaths and connectionPaths fields, which are compared, while a .usda layer stores them.
template <class Function>
void ForEachSpec(const SdfLayerHandle& layer, Function&& function) {
    layer->Traverse(SdfPath::AbsoluteRootPath(), [&](const SdfPath& path) {
        if (!path.IsTargetPath()) {
            function(path);
        }
    });
}

void CompareSpecs(const SdfLayerHandle& a, const SdfLayerHandle& b,
                  const std::set<SdfPath>& packed) {
    const auto mayChange = [&](const SdfLayerHandle& layer, const SdfPath& path) {
        return path.IsPropertyPath() && packed.count(path.GetPrimPath()) &&
               RunsOverVertices(layer, path.GetPrimPath(), path.GetName());
    };
    ForEachSpec(b, [&](const SdfPath& path) {
        if (!a->HasSpec(path) && !mayChange(b, path)) {
            Fail(path.GetString() + " was added");
        }
    });
    ForEachSpec(a, [&](const SdfPath& path) {
        const bool vertexData = mayChange(a, path);
        if (!b->HasSpec(path)) {
            if (!vertexData) {
                Fail(path.GetString() + " is missing");
            }
            return;  // Its values still have to turn up in CompareMesh.
        }
        if (a->GetSpecType(path) != b->GetSpecType(path)) {
            Fail(path.GetString() + " changed its type");
        }
        std::set<TfToken> fields;
        for (const SdfLayerHandle& layer : {a, b}) {
            for (const TfToken& field : layer->ListFields(path)) {
                fields.insert(field);
            }
        }
        for (const TfToken& field : fields) {
            if ((vertexData && field == SdfFieldKeys->Default) ||
                (packed.count(path) && field == SdfChildrenKeys->PropertyChildren) ||
                field == SdfChildrenKeys->RelationshipTargetChildren ||
                field == SdfChildrenKeys->ConnectionChildren) {
                continue;
            }
            if (!SameValue(a->GetField(path, field), b->GetField(path, field))) {
                Fail(path.GetString() + " changed its " + field.GetString());
            }
        }
    });
}

// ---- Vertex data --------------------------------------------------------------------------------

struct Stream {
    TfToken interpolation;
    size_t tuple = 1;
    VtValue values;  // Without indices.
};

std::map<std::string, Stream> Streams(const UsdGeomMesh& mesh) {
    std::map<std::string, Stream> streams;
    const auto add = [&](const std::string& name, const UsdAttribute& attr,
                         const TfToken& interpolation) {
        VtValue value;
        if (attr && attr.Get(&value)) {
            streams[name] = {interpolation, 1, value};
        }
    };
    add("points", mesh.GetPointsAttr(), UsdGeomTokens->vertex);
    add("velocities", mesh.GetVelocitiesAttr(), UsdGeomTokens->vertex);
    add("accelerations", mesh.GetAccelerationsAttr(), UsdGeomTokens->vertex);
    // Indexing can move `normals` to the primvar of that name, which below replaces this entry.
    add("normals", mesh.GetNormalsAttr(), mesh.GetNormalsInterpolation());
    for (const UsdGeomPrimvar& primvar : UsdGeomPrimvarsAPI(mesh).GetPrimvarsWithAuthoredValues()) {
        if (!IsPerCorner(primvar.GetInterpolation())) {
            continue;  // CompareSpecs covers it.
        }
        VtValue value;
        if (!primvar.ComputeFlattened(&value)) {
            Fail("cannot read " + primvar.GetAttr().GetPath().GetString());
        }
        streams[primvar.GetPrimvarName().GetString()] = {
            primvar.GetInterpolation(), static_cast<size_t>(primvar.GetElementSize()), value};
    }
    return streams;
}

void CompareStream(const std::string& name, const Stream& a, const Stream& b,
                   const VtIntArray& aIndices, const VtIntArray& bIndices) {
    if (a.interpolation != b.interpolation || a.tuple != b.tuple ||
        a.values.GetType() != b.values.GetType()) {
        Fail(name + " changed its declaration");
    }
    const bool perVertex = IsPerVertex(a.interpolation);
    if (!IsPerCorner(a.interpolation)) {
        if (!SameValue(a.values, b.values)) {
            Fail(name + " changed");
        }
        return;
    }
    VtVisitValue(a.values, [&](const auto& left) {
        using T = std::decay_t<decltype(left)>;
        if constexpr (VtIsArray<T>::value) {
            const T& right = b.values.UncheckedGet<T>();
            const size_t tuple = a.tuple;
            for (size_t corner = 0; corner < aIndices.size(); ++corner) {
                const size_t i = perVertex ? aIndices.cdata()[corner] : corner;
                const size_t j = perVertex ? bIndices.cdata()[corner] : corner;
                if ((i + 1) * tuple > left.size() || (j + 1) * tuple > right.size()) {
                    Fail(name + " does not cover corner " + std::to_string(corner));
                }
                for (size_t k = 0; k < tuple; ++k) {
                    if (!SameAtCorner(left.cdata()[i * tuple + k],
                                      right.cdata()[j * tuple + k])) {
                        Fail(name + " differs at corner " + std::to_string(corner % 3) +
                             " of triangle " + std::to_string(corner / 3));
                    }
                }
            }
        } else {
            Fail(name + " is not an array");
        }
    });
}

void CompareMesh(const UsdGeomMesh& a, const UsdGeomMesh& b) {
    if (!a || !b) {
        Fail("not a mesh");
    }
    VtIntArray aCounts, bCounts, aIndices, bIndices;
    a.GetFaceVertexCountsAttr().Get(&aCounts);
    b.GetFaceVertexCountsAttr().Get(&bCounts);
    a.GetFaceVertexIndicesAttr().Get(&aIndices);
    b.GetFaceVertexIndicesAttr().Get(&bIndices);
    if (aCounts != bCounts || aIndices.size() != bIndices.size() || aIndices.empty()) {
        Fail("faces changed");
    }
    VtVec3fArray points;
    b.GetPointsAttr().Get(&points);
    if (std::string reason;
        !UsdGeomMesh::ValidateTopology(bIndices, bCounts, points.size(), &reason)) {
        Fail(reason);
    }
    const std::map<std::string, Stream> left = Streams(a);
    const std::map<std::string, Stream> right = Streams(b);
    if (left.size() != right.size()) {
        Fail("the set of primvars changed");
    }
    for (const auto& [name, stream] : left) {
        const auto match = right.find(name);
        if (match == right.end()) {
            Fail(name + " is missing");
        }
        CompareStream(name, stream, match->second, aIndices, bIndices);
    }
}

}  // namespace

void VerifyLayer(const SdfLayerRefPtr& source, const SdfLayerRefPtr& result,
                 const std::vector<PackedMesh>& packed) {
    std::set<SdfPath> paths;
    for (const PackedMesh& mesh : packed) {
        paths.insert(mesh.path);
    }
    CompareSpecs(source, result, paths);
    if (packed.empty()) {
        return;
    }
    // The mask keeps unrelated references, which may not resolve from here, out of it.
    const UsdStagePopulationMask mask(paths.begin(), paths.end());
    const UsdStageRefPtr a = UsdStage::OpenMasked(source, mask, UsdStage::LoadNone);
    const UsdStageRefPtr b = UsdStage::OpenMasked(result, mask, UsdStage::LoadNone);
    if (!a || !b) {
        Fail("cannot open a stage");
    }
    for (const SdfPath& path : paths) {
        try {
            CompareMesh(UsdGeomMesh::Get(a, path), UsdGeomMesh::Get(b, path));
        } catch (const std::runtime_error& error) {
            throw std::runtime_error(path.GetString() + ": " + error.what());
        }
    }
}
