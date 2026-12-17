#include "pack.h"
#include "value_types.h"

#include "pxr/base/tf/fastCompression.h"
#include "pxr/base/tf/stringUtils.h"
#include "pxr/usd/sdf/attributeSpec.h"
#include "pxr/usd/sdf/changeBlock.h"
#include "pxr/usd/sdf/payload.h"
#include "pxr/usd/sdf/primSpec.h"
#include "pxr/usd/sdf/reference.h"
#include "pxr/usd/sdf/schema.h"
#include "pxr/usd/usdGeom/tokens.h"

#include <meshoptimizer.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {

const std::string kPrimvars = "primvars:";
const std::string kIndices = ":indices";
const TfToken kNormalsPrimvar("primvars:normals");

// Why a mesh has to stay as it is.
struct Unsupported : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---- Attributes ---------------------------------------------------------------------------------

bool IsPrimvar(const std::string& name) { return TfStringStartsWith(name, kPrimvars); }

TfToken Interpolation(const SdfAttributeSpecHandle& attr) {
    return attr->GetLayer()->GetFieldAs<TfToken>(
        attr->GetPath(), UsdGeomTokens->interpolation,
        IsPrimvar(attr->GetName()) ? UsdGeomTokens->constant : UsdGeomTokens->vertex);
}

// What an attribute of a mesh has to do with the order and number of its points.
enum class Role {
    Independent,
    Stream,   // Runs over the points or the corners.
    Indices,  // Of a primvar.
    Surface,  // Faces and how to subdivide them.
    Unknown,  // An array that might refer to points.
};

Role RoleOf(const SdfAttributeSpecHandle& attr) {
    static const std::set<std::string> streams = {"points", "normals", "velocities",
                                                  "accelerations"};
    static const std::set<std::string> surface = {"faceVertexCounts", "faceVertexIndices",
                                                  "subdivisionScheme"};
    static const std::set<std::string> independentArrays = {
        "holeIndices", "extent", "xformOpOrder", "skel:joints", "skel:blendShapes"};
    const std::string& name = attr->GetName();
    if (IsPrimvar(name) && TfStringEndsWith(name, kIndices)) {
        return Role::Indices;
    }
    if (IsPrimvar(name) || streams.count(name)) {
        const TfToken interpolation = Interpolation(attr);
        return interpolation == UsdGeomTokens->constant || interpolation == UsdGeomTokens->uniform
                   ? Role::Independent
                   : Role::Stream;
    }
    if (surface.count(name)) {
        return Role::Surface;
    }
    return attr->GetTypeName().IsArray() && !independentArrays.count(name) ? Role::Unknown
                                                                           : Role::Independent;
}

// The name under which a stream can have indices, or none. `normals` cannot have any, but the
// primvar that takes precedence over it can.
TfToken IndexedName(const SdfAttributeSpecHandle& attr) {
    if (IsPrimvar(attr->GetName())) {
        return attr->GetNameToken();
    }
    return attr->GetName() == "normals" &&
                   !attr->GetLayer()->HasSpec(
                       attr->GetPath().GetPrimPath().AppendProperty(kNormalsPrimvar))
               ? kNormalsPrimvar
               : TfToken();
}

void CheckRelations(const SdfPrimSpecHandle& prim) {
    const SdfLayerHandle layer = prim->GetLayer();
    if (layer->HasSpec(prim->GetPath().AppendProperty(TfToken("skel:blendShapeTargets")))) {
        throw Unsupported("blend shapes refer to its points by index");
    }
    for (const SdfPrimSpecHandle& child : prim->GetNameChildren()) {
        if (layer->GetFieldAs<TfToken>(child->GetPath().AppendProperty(UsdGeomTokens->elementType),
                                       SdfFieldKeys->Default,
                                       UsdGeomTokens->face) != UsdGeomTokens->face) {
            throw Unsupported("subset " + child->GetName() + " does not select faces");
        }
    }
}

// ---- Composition --------------------------------------------------------------------------------

// How the prims of a layer bring each other in. All keys are without variant selections.
struct Composition {
    // Both ends of every arc within the layer, each under the other.
    std::multimap<SdfPath, SdfPath> arcs;
    // Prims with arcs to other files.
    std::set<SdfPath> external;
    // The prim specs that hold opinions on a path, including those in variants.
    std::multimap<SdfPath, SdfPath> specs;
    std::vector<SdfPath> meshes;
};

template <class ListOp, class Function>
void ForEachItem(const SdfLayerHandle& layer, const SdfPath& path, const TfToken& field,
                 Function&& function) {
    for (const auto& item : layer->GetFieldAs<ListOp>(path, field).GetAppliedItems()) {
        function(item);
    }
}

Composition ReadComposition(const SdfLayerHandle& layer) {
    Composition result;
    layer->Traverse(SdfPath::AbsoluteRootPath(), [&](const SdfPath& spec) {
        if (!spec.IsPrimOrPrimVariantSelectionPath()) {
            return;
        }
        const SdfPath path = spec.StripAllVariantSelections();
        result.specs.emplace(path, spec);
        const auto link = [&](const SdfPath& target) {
            result.arcs.emplace(path, target);
            result.arcs.emplace(target, path);
        };
        const auto add = [&](const auto& arc) {
            if (!arc.GetAssetPath().empty()) {
                result.external.insert(path);
            } else {
                link(arc.GetPrimPath().IsEmpty() ? layer->GetDefaultPrimAsPath()
                                                 : arc.GetPrimPath());
            }
        };
        ForEachItem<SdfReferenceListOp>(layer, spec, SdfFieldKeys->References, add);
        ForEachItem<SdfPayloadListOp>(layer, spec, SdfFieldKeys->Payload, add);
        ForEachItem<SdfPathListOp>(layer, spec, SdfFieldKeys->InheritPaths, link);
        ForEachItem<SdfPathListOp>(layer, spec, SdfFieldKeys->Specializes, link);
        if (layer->HasField(spec, SdfFieldKeys->Clips) ||
            layer->HasField(spec, SdfFieldKeys->ClipSets)) {
            result.external.insert(path);
        }
        if (layer->GetFieldAs<TfToken>(spec, SdfFieldKeys->TypeName) == "Mesh") {
            result.meshes.push_back(spec);
        }
    });
    return result;
}

// Calls `visit` with every path in the layer whose opinions can end up on the same composed prim as
// those on `mesh`, starting with `mesh` itself.
template <class Function>
void ForEachCombined(const SdfPath& mesh, const Composition& composition, Function&& visit) {
    constexpr size_t maxDepth = 256;  // Only a cycle of arcs gets there.
    std::set<SdfPath> found = {mesh};
    std::vector<SdfPath> pending = {mesh};
    while (!pending.empty()) {
        const SdfPath path = pending.back();
        pending.pop_back();
        visit(path);
        for (SdfPath prefix = path; prefix.IsPrimPath(); prefix = prefix.GetParentPath()) {
            if (composition.external.count(prefix)) {
                throw Unsupported("arcs on " + prefix.GetString() +
                                  " can bring in opinions from other files");
            }
            const auto [first, last] = composition.arcs.equal_range(prefix);
            for (auto arc = first; arc != last; ++arc) {
                const SdfPath other = path.ReplacePrefix(prefix, arc->second);
                if (other.GetPathElementCount() > maxDepth) {
                    throw Unsupported("arcs on " + prefix.GetString() + " form a cycle");
                }
                if (found.insert(other).second) {
                    pending.push_back(other);
                }
            }
        }
    }
}

void CheckComposition(const SdfLayerHandle& layer, const Composition& composition,
                      const SdfPath& mesh) {
    if (layer->GetNumSubLayerPaths()) {
        throw Unsupported("the layer has sublayers, which can hold opinions on the mesh");
    }
    if (layer->HasRelocates()) {
        throw Unsupported("the layer has relocates");
    }
    if (mesh.ContainsPrimVariantSelection()) {
        throw Unsupported("authored inside a variant");
    }
    for (SdfPath path = mesh; path.IsPrimPath(); path = path.GetParentPath()) {
        if (!layer->GetFieldAs<bool>(path, SdfFieldKeys->Active, true)) {
            throw Unsupported(path.GetString() + " is inactive");
        }
    }

    // Even a single value stops fitting if packing puts indices under it.
    std::set<TfToken> rewritten;
    for (const SdfAttributeSpecHandle& attr : layer->GetPrimAtPath(mesh)->GetAttributes()) {
        if (RoleOf(attr) == Role::Stream) {
            rewritten.insert({attr->GetNameToken(), IndexedName(attr)});
        }
    }
    ForEachCombined(mesh, composition, [&](const SdfPath& path) {
        const auto [first, last] = composition.specs.equal_range(path);
        for (auto spec = first; spec != last; ++spec) {
            if (spec->second == mesh) {
                continue;
            }
            const SdfPrimSpecHandle prim = layer->GetPrimAtPath(spec->second);
            for (const SdfAttributeSpecHandle& attr : prim->GetAttributes()) {
                if (RoleOf(attr) != Role::Independent || rewritten.count(attr->GetNameToken())) {
                    throw Unsupported(attr->GetPath().GetString() + " overrides its vertex data");
                }
            }
            CheckRelations(prim);
        }
    });
}

// ---- Attribute values ---------------------------------------------------------------------------

// The default value of an attribute that may be rewritten. Empty if it has none.
VtValue StaticValue(const SdfAttributeSpecHandle& attr) {
    if (!attr) {
        return VtValue();
    }
    const std::string& name = attr->GetName();
    if (attr->HasInfo(SdfFieldKeys->TimeSamples) || attr->HasInfo(SdfFieldKeys->Spline)) {
        throw Unsupported(name + " is animated");
    }
    if (attr->HasConnectionPaths()) {
        throw Unsupported(name + " is connected");
    }
    if (!attr->HasDefaultValue()) {
        return VtValue();
    }
    VtValue value = attr->GetDefaultValue();
    return value.IsHolding<SdfValueBlock>() ? VtValue() : value;
}

VtValue StaticValue(const SdfPrimSpecHandle& prim, const TfToken& name) {
    return StaticValue(prim->GetLayer()->GetAttributeAtPath(prim->GetPath().AppendProperty(name)));
}

template <class Array>
Array RequiredArray(const SdfPrimSpecHandle& prim, const TfToken& name) {
    const VtValue value = StaticValue(prim, name);
    if (!value.IsHolding<Array>()) {
        throw Unsupported("no usable value for " + name.GetString());
    }
    return value.UncheckedGet<Array>();
}

// An array with the elements of `value` at `sources`, where `tuple` values make one element.
VtValue Gathered(const VtValue& value, const VtIntArray& sources, size_t tuple) {
    return VtVisitValue(value, [&](const auto& array) -> VtValue {
        using Array = std::decay_t<decltype(array)>;
        if constexpr (VtIsArray<Array>::value) {
            Array result(sources.size() * tuple);
            auto* to = result.data();
            for (const int source : sources.AsConst()) {
                to = std::copy_n(array.cdata() + source * tuple, tuple, to);
            }
            return VtValue::Take(result);
        } else {
            throw Unsupported("has a value type that cannot be reordered");
        }
    });
}

// Adds the memory of `value`, `tuple` values per vertex, to what makes two vertices equal.
void AppendBits(const VtValue& value, size_t tuple, std::vector<meshopt_Stream>* streams) {
    constexpr size_t maxSize = 256;  // Per meshopt_Stream.
    VtVisitValue(value, [&](const auto& array) {
        using Array = std::decay_t<decltype(array)>;
        if constexpr (VtIsArray<Array>::value) {
            const size_t stride = tuple * sizeof(typename Array::value_type);
            const char* data = reinterpret_cast<const char*>(array.cdata());
            for (size_t at = 0; at < stride; at += maxSize) {
                streams->push_back({data + at, std::min(maxSize, stride - at), stride});
            }
        } else {
            throw Unsupported("has a value type that cannot be reordered");
        }
    });
}

// ---- Streams ------------------------------------------------------------------------------------

// The new state of one attribute that runs over the points or the corners of a mesh.
struct Stream {
    TfToken name;
    TfToken indexedName;  // Empty if it cannot get indices.
    VtValue values;
    VtIntArray indices;  // Empty if the values are not indexed.
    size_t tuple = 1;    // Values per element.
    bool perVertex = false;
    bool deduplicate = false;
};

// Adds nothing for an attribute without a value.
void ReadStream(const SdfAttributeSpecHandle& attr, size_t vertices, size_t corners,
                std::vector<Stream>* streams) {
    const std::string& name = attr->GetName();
    const TfToken interpolation = Interpolation(attr);
    const bool perVertex =
        interpolation == UsdGeomTokens->vertex || interpolation == UsdGeomTokens->varying;
    if (!perVertex && interpolation != UsdGeomTokens->faceVarying) {
        throw Unsupported(name + " has unknown interpolation " + interpolation.GetString());
    }
    const VtValue value = StaticValue(attr);
    VtValue indices;
    if (IsPrimvar(name)) {
        indices = StaticValue(attr->GetLayer()->GetAttributeAtPath(
            attr->GetPath().GetPrimPath().AppendProperty(TfToken(name + kIndices))));
    }
    if (value.IsEmpty()) {
        if (!indices.IsEmpty()) {
            throw Unsupported(name + " has indices but no values");
        }
        return;
    }
    if (!value.IsArrayValued()) {
        throw Unsupported(name + " is not an array");
    }

    Stream stream;
    stream.name = attr->GetNameToken();
    stream.values = value;
    stream.perVertex = perVertex;
    if (IsPrimvar(name)) {
        const int tuple =
            attr->GetLayer()->GetFieldAs<int>(attr->GetPath(), UsdGeomTokens->elementSize, 1);
        if (tuple < 1) {
            throw Unsupported(name + " has an invalid elementSize");
        }
        stream.tuple = static_cast<size_t>(tuple);
    }
    // New indices would break the one that marks values as not authored.
    if (stream.tuple == 1 && !attr->HasInfo(UsdGeomTokens->unauthoredValuesIndex)) {
        const TfToken role = attr->GetTypeName().GetRole();
        stream.indexedName = IndexedName(attr);
        stream.deduplicate = !stream.indexedName.IsEmpty() &&
                             (name == "normals" || name == "primvars:st" ||
                              role == SdfValueRoleNames->TextureCoordinate ||
                              role == SdfValueRoleNames->Normal);
    }

    const size_t needed = perVertex ? vertices : corners;
    size_t have = value.GetArraySize();
    size_t want = needed * stream.tuple;
    if (!indices.IsEmpty()) {
        if (!indices.IsHolding<VtIntArray>()) {
            throw Unsupported(name + " has indices that are not int[]");
        }
        stream.indices = indices.UncheckedGet<VtIntArray>();
        const size_t available = value.GetArraySize() / stream.tuple;
        for (const int index : stream.indices.AsConst()) {
            if (index < 0 || static_cast<size_t>(index) >= available) {
                throw Unsupported(name + " has indices outside its values");
            }
        }
        have = stream.indices.size();
        want = needed;
    }
    if (have != want) {
        throw Unsupported(TfStringPrintf("%s has %zu values where the mesh needs %zu", name.c_str(),
                                         have, want));
    }
    if (stream.deduplicate && !stream.indices.empty()) {
        // Start over from the plain values. The existing indices may not be the best ones.
        stream.values = Gathered(value, stream.indices, 1);
        stream.indices = {};
    }
    streams->push_back(std::move(stream));
}

// The bytes a .usdc file takes for an int array: deltas in 2-bit codes plus variable length
// integers, then LZ4. See pxr/usd/sdf/integerCoding.cpp, whose header is private.
size_t CompressedSize(const VtIntArray& ints) {
    const size_t count = ints.size();
    if (count < 16) {
        return count * sizeof(int);
    }
    std::vector<int32_t> deltas(count);
    std::unordered_map<int32_t, size_t> frequency;
    int32_t common = 0;
    size_t commonCount = 0;
    uint32_t previous = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t current = static_cast<uint32_t>(ints.cdata()[i]);
        const int32_t delta = static_cast<int32_t>(current - previous);
        previous = current;
        deltas[i] = delta;
        const size_t seen = ++frequency[delta];
        if (seen > commonCount || (seen == commonCount && delta > common)) {
            common = delta;
            commonCount = seen;
        }
    }
    std::vector<char> encoded(sizeof(int32_t) + (count + 3) / 4);
    std::memcpy(encoded.data(), &common, sizeof(common));
    for (size_t i = 0; i < count; ++i) {
        const int32_t delta = deltas[i];
        if (delta == common) {
            continue;
        }
        const int code = delta == static_cast<int8_t>(delta) ? 1
                         : delta == static_cast<int16_t>(delta) ? 2 : 3;
        encoded[sizeof(int32_t) + i / 4] |= static_cast<char>(code << (i % 4 * 2));
        const char* bytes = reinterpret_cast<const char*>(&delta);
        encoded.insert(encoded.end(), bytes, bytes + (size_t(1) << (code - 1)));
    }
    std::vector<char> compressed(TfFastCompression::GetCompressedBufferSize(encoded.size()));
    return TfFastCompression::CompressToBuffer(encoded.data(), compressed.data(), encoded.size());
}

// Gives the stream indices if that takes fewer bytes. Only values with equal bits become one, so
// 0.0 and -0.0 or two different NaNs stay distinct.
void Deduplicate(Stream* stream) {
    const VtValue flat = stream->values;
    VtVisitValue(flat, [&](const auto& array) {
        using Array = std::decay_t<decltype(array)>;
        if constexpr (VtIsArray<Array>::value) {
            using Element = typename Array::value_type;
            if constexpr (GfIsGfVec<Element>::value) {
                const size_t count = array.size();
                std::vector<unsigned> remap(count);
                const size_t unique = meshopt_generateVertexRemap(
                    remap.data(), nullptr, count, array.cdata(), count, sizeof(Element));
                const VtIntArray indices(remap.begin(), remap.end());
                if (unique == count || unique * sizeof(Element) + CompressedSize(indices) >=
                                           count * sizeof(Element)) {
                    return;
                }
                Array values(unique);
                meshopt_remapVertexBuffer(values.data(), array.cdata(), count, sizeof(Element),
                                          remap.data());
                stream->values = VtValue::Take(values);
                stream->indices = indices;
            }
        }
    });
}

// ---- Meshes -------------------------------------------------------------------------------------

// The new state of a mesh. Authored only once all of it is known to be supported.
struct Mesh {
    SdfPrimSpecHandle prim;
    VtIntArray faceVertexIndices;
    size_t oldVertices = 0;
    size_t newVertices = 0;
    std::vector<Stream> streams;
};

// Welds vertices with equal bits in every stream, drops unused ones and orders the rest by first
// use. Rewrites `corners` to match and returns an old vertex for each new one.
VtIntArray MapVertices(const std::vector<Stream>& streams, size_t vertices,
                       std::vector<unsigned>* corners) {
    std::vector<meshopt_Stream> bits;
    for (const Stream& stream : streams) {
        if (stream.perVertex) {
            if (stream.indices.empty()) {
                AppendBits(stream.values, stream.tuple, &bits);
            } else {
                bits.push_back({stream.indices.cdata(), sizeof(int), sizeof(int)});
            }
        }
    }
    std::vector<unsigned> weld(vertices);
    const size_t welded = meshopt_generateVertexRemapMulti(
        weld.data(), corners->data(), corners->size(), vertices, bits.data(), bits.size());
    meshopt_remapIndexBuffer(corners->data(), corners->data(), corners->size(), weld.data());

    // Welding happens to number vertices by first use already, but does not promise to.
    std::vector<unsigned> order(welded);
    meshopt_optimizeVertexFetchRemap(order.data(), corners->data(), corners->size(), welded);
    meshopt_remapIndexBuffer(corners->data(), corners->data(), corners->size(), order.data());

    VtIntArray sources(welded);
    int* out = sources.data();
    for (size_t old = 0; old < vertices; ++old) {
        if (weld[old] != ~0u) {  // Used by a face.
            out[order[weld[old]]] = static_cast<int>(old);
        }
    }
    return sources;
}

Mesh PlanMesh(const SdfPrimSpecHandle& prim) {
    // A subdivided surface could tessellate differently, so only plain polygons qualify.
    const TfToken scheme = StaticValue(prim, UsdGeomTokens->subdivisionScheme)
                               .GetWithDefault<TfToken>(UsdGeomTokens->catmullClark);
    if (scheme != UsdGeomTokens->none) {
        throw Unsupported("subdivisionScheme is " + scheme.GetString() + ", not none");
    }
    CheckRelations(prim);

    const auto points = RequiredArray<VtVec3fArray>(prim, UsdGeomTokens->points);
    const auto counts = RequiredArray<VtIntArray>(prim, UsdGeomTokens->faceVertexCounts);
    const auto indices = RequiredArray<VtIntArray>(prim, UsdGeomTokens->faceVertexIndices);
    if (points.empty() || counts.empty()) {
        throw Unsupported("has no geometry");
    }
    for (const int count : counts.AsConst()) {
        if (count != 3) {
            throw Unsupported("has faces that are not triangles");
        }
    }
    if (indices.size() != counts.size() * 3) {
        throw Unsupported("faceVertexCounts and faceVertexIndices disagree");
    }
    if (std::max(points.size(), indices.size()) >
        static_cast<size_t>(std::numeric_limits<int>::max())) {
        throw Unsupported("is too large");
    }
    std::vector<unsigned> corners(indices.size());
    for (size_t i = 0; i < indices.size(); ++i) {
        const int index = indices.cdata()[i];
        if (index < 0 || static_cast<size_t>(index) >= points.size()) {
            throw Unsupported("faceVertexIndices go outside its points");
        }
        corners[i] = static_cast<unsigned>(index);
    }

    Mesh mesh;
    mesh.prim = prim;
    mesh.oldVertices = points.size();
    for (const SdfAttributeSpecHandle& attr : prim->GetAttributes()) {
        const Role role = RoleOf(attr);
        if (role == Role::Stream) {
            ReadStream(attr, points.size(), corners.size(), &mesh.streams);
        } else if (role == Role::Unknown) {
            throw Unsupported("array attribute " + attr->GetName() +
                              " might depend on the vertex order");
        }
    }

    const VtIntArray sources = MapVertices(mesh.streams, points.size(), &corners);
    mesh.newVertices = sources.size();
    mesh.faceVertexIndices.assign(corners.begin(), corners.end());
    for (Stream& stream : mesh.streams) {
        if (stream.perVertex && stream.indices.empty()) {
            stream.values = Gathered(stream.values, sources, stream.tuple);
        } else if (stream.perVertex) {
            stream.indices =
                Gathered(VtValue(stream.indices), sources, 1).UncheckedGet<VtIntArray>();
        }
        if (stream.deduplicate) {
            Deduplicate(&stream);
        }
    }
    return mesh;
}

// ---- Arrays that differ only in the sign of zeros -----------------------------------------------

bool IsVecArray(const VtValue& value) {
    return VtVisitValue(value, [](const auto& array) -> bool {
        using Array = std::decay_t<decltype(array)>;
        if constexpr (VtIsArray<Array>::value) {
            return GfIsGfVec<typename Array::value_type>::value;
        } else {
            return false;
        }
    });
}

// The .usdc writer stores arrays that compare equal once. 0.0 equals -0.0, so one of two such
// arrays would come back with the other's signs. Short arrays of unique normals make that likely.
class ArrayRegistry {
public:
    // `owner` is the attribute that holds the array so far, empty for a new array.
    void Add(const VtValue& value, const SdfPath& owner) {
        if (IsVecArray(value)) {
            _arrays.emplace(value.GetHash(), Entry{value, owner});
        }
    }

    // Whether a registered array is equal to `value` but has other bits. Those that `mesh` is about
    // to replace do not count.
    bool Clashes(const VtValue& value, const Mesh& mesh) const {
        if (!IsVecArray(value)) {
            return false;
        }
        const auto [first, last] = _arrays.equal_range(value.GetHash());
        return std::any_of(first, last, [&](const auto& item) {
            const Entry& entry = item.second;
            return entry.value == value && !SameBits(entry.value, value) &&
                   !IsReplaced(entry.owner, mesh);
        });
    }

private:
    struct Entry {
        VtValue value;
        SdfPath owner;
    };

    static bool IsReplaced(const SdfPath& owner, const Mesh& mesh) {
        return owner.GetPrimPath() == mesh.prim->GetPath() &&
               std::any_of(mesh.streams.begin(), mesh.streams.end(), [&](const Stream& stream) {
                   return stream.name == owner.GetNameToken();
               });
    }

    static bool SameBits(const VtValue& a, const VtValue& b) {
        return VtVisitValue(a, [&](const auto& left) -> bool {
            using Array = std::decay_t<decltype(left)>;
            if constexpr (VtIsArray<Array>::value) {
                if constexpr (GfIsGfVec<typename Array::value_type>::value) {
                    const Array& right = b.UncheckedGet<Array>();
                    return std::memcmp(left.cdata(), right.cdata(),
                                       left.size() * sizeof(left.cdata()[0])) == 0;
                }
            }
            return true;
        });
    }

    std::unordered_multimap<size_t, Entry> _arrays;
};

// Makes every array of the mesh survive next to the registered ones, then registers it too.
void ResolveClashes(Mesh* mesh, ArrayRegistry* registry) {
    for (Stream& stream : mesh->streams) {
        while (registry->Clashes(stream.values, *mesh)) {
            if (stream.indexedName.IsEmpty()) {
                throw Unsupported(stream.name.GetString() +
                                  " differs from another mesh's only in the sign of zeros, which "
                                  ".usdc files cannot hold");
            }
            VtIntArray longer(stream.values.GetArraySize());
            std::iota(longer.begin(), longer.end(), 0);
            if (stream.indices.empty()) {
                stream.indices = longer;
            }
            // An extra value that no index uses makes the array different.
            longer.push_back(0);
            stream.values = Gathered(stream.values, longer, 1);
        }
        registry->Add(stream.values, SdfPath());
    }
}

// ---- Authoring ----------------------------------------------------------------------------------

void Check(bool ok, const SdfPath& path) {
    if (!ok) {
        throw std::runtime_error("cannot author " + path.GetString());
    }
}

// Sdf ignores a value that equals the current one, and 0.0 equals -0.0. Clearing it first makes
// sure that the new bits arrive.
void SetValue(const SdfAttributeSpecHandle& attr, const VtValue& value, const SdfPath& path) {
    Check(bool(attr), path);
    attr->ClearDefaultValue();
    Check(attr->SetDefaultValue(value), path);
}

void Apply(const Mesh& mesh) {
    const SdfLayerHandle layer = mesh.prim->GetLayer();
    const SdfPath prim = mesh.prim->GetPath();
    const SdfPath faces = prim.AppendProperty(UsdGeomTokens->faceVertexIndices);
    SetValue(layer->GetAttributeAtPath(faces), VtValue(mesh.faceVertexIndices), faces);
    for (const Stream& stream : mesh.streams) {
        SdfPath path = prim.AppendProperty(stream.name);
        if (!stream.indices.empty() && !stream.indexedName.IsEmpty() &&
            stream.indexedName != stream.name) {
            const SdfPath moved = prim.AppendProperty(stream.indexedName);
            const SdfAttributeSpecHandle from = layer->GetAttributeAtPath(path);
            const TfToken interpolation = Interpolation(from);
            Check(bool(SdfAttributeSpec::New(mesh.prim, stream.indexedName.GetString(),
                                             from->GetTypeName(), from->GetVariability(),
                                             from->IsCustom())),
                  moved);
            // Not SdfCopySpec, which orders fields by the addresses of their names. Those change
            // from run to run, and so would the bytes of the file.
            for (const TfToken& field : layer->ListFields(path)) {
                layer->SetField(moved, field, layer->GetField(path, field));
            }
            mesh.prim->RemoveProperty(from);
            path = moved;
            // Primvars have another default.
            layer->GetAttributeAtPath(path)->SetInfo(UsdGeomTokens->interpolation,
                                                     VtValue(interpolation));
        }
        SetValue(layer->GetAttributeAtPath(path), stream.values, path);

        const SdfPath indicesPath = prim.AppendProperty(TfToken(path.GetName() + kIndices));
        SdfAttributeSpecHandle indices = layer->GetAttributeAtPath(indicesPath);
        if (stream.indices.empty()) {
            if (indices) {
                mesh.prim->RemoveProperty(indices);
            }
            continue;
        }
        if (!indices) {
            indices = SdfAttributeSpec::New(mesh.prim, indicesPath.GetName(),
                                            SdfValueTypeNames->IntArray);
        }
        SetValue(indices, VtValue(stream.indices), indicesPath);
    }
}

}  // namespace

PackReport PackLayer(const SdfLayerHandle& layer) {
    const Composition composition = ReadComposition(layer);
    ArrayRegistry registry;
    layer->Traverse(SdfPath::AbsoluteRootPath(), [&](const SdfPath& path) {
        if (path.IsPropertyPath()) {
            registry.Add(layer->GetField(path, SdfFieldKeys->Default), path);
        }
    });

    PackReport report;
    std::vector<Mesh> meshes;
    for (const SdfPath& path : composition.meshes) {
        try {
            CheckComposition(layer, composition, path);
            Mesh mesh = PlanMesh(layer->GetPrimAtPath(path));
            ResolveClashes(&mesh, &registry);
            report.packed.push_back({path, mesh.faceVertexIndices.size() / 3, mesh.oldVertices,
                                     mesh.newVertices});
            meshes.push_back(std::move(mesh));
        } catch (const Unsupported& reason) {
            report.skipped.push_back({path, reason.what()});
        }
    }
    // Only now, because the checks have to see what the other meshes looked like before.
    for (const Mesh& mesh : meshes) {
        SdfChangeBlock block;
        Apply(mesh);
    }
    return report;
}
