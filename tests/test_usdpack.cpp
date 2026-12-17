#include "pack.h"
#include "verify.h"

#include "pxr/usd/sdf/attributeSpec.h"
#include "pxr/usd/sdf/primSpec.h"
#include "pxr/usd/usd/stage.h"
#include "pxr/usd/usdGeom/primvarsAPI.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <stdexcept>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {

#define CHECK(condition)                                                                   \
    do {                                                                                   \
        if (!(condition)) {                                                                \
            throw std::runtime_error(std::string("line ") + std::to_string(__LINE__) +     \
                                     ": " #condition);                                     \
        }                                                                                  \
    } while (false)

SdfLayerRefPtr Layer(const std::string& text) {
    const SdfLayerRefPtr layer = SdfLayer::CreateAnonymous(".usda");
    CHECK(layer->ImportFromString("#usda 1.0\n" + text));
    return layer;
}

// Two triangles over five points, one of which no face uses and two of which are equal.
const std::string kBody = R"(
    uniform token subdivisionScheme = "none"
    int[] faceVertexCounts = [3, 3]
    int[] faceVertexIndices = [4, 2, 0, 3, 0, 2]
    point3f[] points = [(0, 0, 0), (9, 9, 9), (1, 0, 0), (1, 0, 0), (0, 1, 0)]
)";

std::string MeshText(const std::string& extra, const std::string& name = "M") {
    return "def Mesh \"" + name + "\" {" + kBody + extra + "}\n";
}

SdfLayerRefPtr SavedAndReopened(const SdfLayerRefPtr& layer) {
    CHECK(layer->Export("test.usdc"));
    return SdfLayer::OpenAsAnonymous("test.usdc");
}

struct Packed {
    SdfLayerRefPtr source, result;
    PackReport report;
    UsdStageRefPtr stage;

    explicit Packed(const std::string& text) : source(Layer(text)) {
        result = SdfLayer::CreateAnonymous(".usda");
        result->TransferContent(source);
        report = PackLayer(result);
        VerifyLayer(source, result, report.packed);
        VerifyLayer(source, SavedAndReopened(result), report.packed);
        stage = UsdStage::Open(result);
    }
    template <class T>
    T Get(const char* path) const {
        T value{};
        const UsdAttribute attr = stage->GetAttributeAtPath(SdfPath(path));
        CHECK(attr && attr.Get(&value));
        return value;
    }
    bool Has(const char* path) const { return bool(result->GetObjectAtPath(SdfPath(path))); }
};

void Untouched(const std::string& text, const std::string& reason, size_t meshes = 1) {
    const Packed packed(text);
    std::string before, after;
    packed.source->ExportToString(&before);
    packed.result->ExportToString(&after);
    CHECK(before == after);
    CHECK(packed.report.packed.empty());
    CHECK(packed.report.skipped.size() == meshes);
    if (packed.report.skipped[0].reason.find(reason) == std::string::npos) {
        throw std::runtime_error("expected '" + reason + "', got '" +
                                 packed.report.skipped[0].reason + "'");
    }
}

void OrdersAndCleansVertices() {
    const Packed packed(MeshText(""));
    CHECK(packed.report.packed.size() == 1);
    CHECK(packed.report.packed[0].oldVertices == 5);
    CHECK(packed.report.packed[0].newVertices == 3);
    CHECK((packed.Get<VtIntArray>("/M.faceVertexIndices") == VtIntArray{0, 1, 2, 1, 2, 1}));
    CHECK((packed.Get<VtVec3fArray>("/M.points") ==
           VtVec3fArray{GfVec3f(0, 1, 0), GfVec3f(1, 0, 0), GfVec3f(0, 0, 0)}));
}

void KeepsVerticesApartThatDifferInAnyStream() {
    // Points 2 and 3 coincide but carry another id.
    const Packed packed(MeshText(R"(
    int[] primvars:id = [0, 1, 2, 3, 4] (interpolation = "vertex")
)"));
    CHECK(packed.report.packed[0].newVertices == 4);
    CHECK((packed.Get<VtIntArray>("/M.primvars:id") == VtIntArray{4, 2, 0, 3}));
}

void RemapsEveryStream() {
    const Packed packed(MeshText(R"(
    string[] primvars:names = ["a", "b", "c", "d", "e"] (interpolation = "varying")
    float[] primvars:pairs = [0, 1, 10, 11, 20, 21, 30, 31, 40, 41] (
        elementSize = 2
        interpolation = "vertex"
    )
    color3f[] primvars:tint = [(1, 0, 0), (0, 1, 0)] (interpolation = "vertex")
    int[] primvars:tint:indices = [0, 1, 1, 0, 1]
    color3f[] primvars:displayColor = [(1, 1, 1)] (interpolation = "constant")
    vector3f[] velocities = [(0, 0, 0), (1, 1, 1), (2, 2, 2), (3, 3, 3), (4, 4, 4)]
    float[] primvars:corner = [0, 1, 2, 3, 4, 5] (interpolation = "faceVarying")
)"));
    CHECK((packed.Get<VtStringArray>("/M.primvars:names") == VtStringArray{"e", "c", "a", "d"}));
    CHECK((packed.Get<VtFloatArray>("/M.primvars:pairs") ==
           VtFloatArray{40, 41, 20, 21, 0, 1, 30, 31}));
    CHECK((packed.Get<VtIntArray>("/M.primvars:tint:indices") == VtIntArray{1, 1, 0, 0}));
    CHECK((packed.Get<VtFloatArray>("/M.primvars:corner") == VtFloatArray{0, 1, 2, 3, 4, 5}));
}

// A strip of `count` unconnected triangles with few distinct normals and UVs.
std::string Strip(int count, const std::string& normals, const std::string& st) {
    std::string points, indices, counts, n, uv;
    for (int i = 0; i < count * 3; ++i) {
        points += "(" + std::to_string(i) + ", " + std::to_string(i % 3) + ", 0),";
        indices += std::to_string(count * 3 - 1 - i) + ",";
        counts += i % 3 ? "" : "3,";
        n += i / 3 % 2 ? "(0, 0, 1)," : "(0, 1, 0),";
        uv += i % 2 ? "(0.5, -0.0)," : "(0.5, 0.0),";
    }
    return "def Mesh \"M\" { uniform token subdivisionScheme = \"none\"\n"
           "int[] faceVertexCounts = [" + counts + "]\nint[] faceVertexIndices = [" + indices +
           "]\npoint3f[] points = [" + points + "]\nnormal3f[] " + normals + "= [" + n +
           "] (customData = { int kept = 1 })\n"
           "texCoord2f[] primvars:st = [" + uv + "] (interpolation = \"" + st + "\")\n}";
}

void IndexesUvsAndNormals() {
    for (const char* interpolation : {"vertex", "faceVarying"}) {
        const Packed packed(Strip(40, "normals", interpolation));
        CHECK(!packed.Has("/M.normals"));
        CHECK(packed.Get<VtVec3fArray>("/M.primvars:normals").size() == 2);
        CHECK(packed.Get<VtIntArray>("/M.primvars:normals:indices").size() == 120);
        const UsdAttribute normals =
            packed.stage->GetAttributeAtPath(SdfPath("/M.primvars:normals"));
        CHECK(UsdGeomPrimvar(normals).GetInterpolation() == UsdGeomTokens->vertex);
        CHECK(normals.GetCustomDataByKey(TfToken("kept")) == VtValue(1));
        // 0.0 and -0.0 are equal but not the same bits.
        const auto st = packed.Get<VtVec2fArray>("/M.primvars:st");
        CHECK(st.size() == 2);
        CHECK(std::signbit(st[0][1]) != std::signbit(st[1][1]));
    }
}

void MovesSignedZeros() {
    // The new order of these points and normals differs from the old one only in the sign of zeros.
    const Packed packed(R"(def Mesh "M" {
    uniform token subdivisionScheme = "none"
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [2, 1, 0]
    point3f[] points = [(0, 0, 0), (0, -0.0, 0), (-0.0, 0, 0)]
    normal3f[] normals = [(0, 0, -0.0), (0, 0, 0), (0, -0.0, 0)]
})");
    CHECK(std::signbit(packed.Get<VtVec3fArray>("/M.points")[0][0]));
    CHECK(!std::signbit(packed.Get<VtVec3fArray>("/M.points")[2][0]));
}

// Two meshes whose `attribute` values are equal, but zeros have another sign in the second.
std::string TwinText(const std::string& attribute) {
    std::string second = MeshText(attribute, "N");
    for (size_t at = 0; (at = second.find("+0", at)) != std::string::npos; ++at) {
        second[at] = '-';
    }
    std::string first = MeshText(attribute);
    first.erase(std::remove(first.begin(), first.end(), '+'), first.end());
    return first + second;
}

void KeepsEqualArraysWithOtherZerosApart() {
    // The .usdc writer would merge these.
    const Packed normals(TwinText("normal3f[] normals = [(+0, 1, 2), (3, 1, 2), (4, 1, 2), "
                                  "(4, 1, 2), (6, 1, 2)]\n"));
    CHECK(normals.report.packed.size() == 2);

    const Packed velocities(TwinText("vector3f[] velocities = [(+0, 1, 2), (3, 1, 2), (4, 1, 2), "
                                     "(4, 1, 2), (6, 1, 2)]\n"));
    CHECK(velocities.report.packed.size() == 1);
    CHECK(velocities.report.skipped.at(0).reason.find("sign of zeros") != std::string::npos);

    const std::string colors = TwinText(
        "color3f[] primvars:c = [(+0, 1, 2), (3, 1, 2), (4, 1, 2), (4, 1, 2), (6, 1, 2), (7, 1, 2)]"
        " (interpolation = \"faceVarying\")\n");
    CHECK(Packed(colors).report.packed.size() == 2);

    // N drops out because of its velocities and keeps its points, which the new ones of O equal.
    const Packed chain(TwinText("vector3f[] velocities = [(+0, 1, 2), (3, 1, 2), (4, 1, 2), "
                                "(4, 1, 2), (6, 1, 2)]\n") + R"(def Mesh "O" {
    uniform token subdivisionScheme = "none"
    int[] faceVertexCounts = [3, 3]
    int[] faceVertexIndices = [0, 1, 2, 3, 4, 0]
    point3f[] points = [(0, 0, -0.0), (9, 9, 9), (1, 0, 0), (1, 0, 0), (0, 1, 0)]
    int[] primvars:id = [0, 1, 2, 3, 4] (interpolation = "vertex")
})");
    CHECK(chain.report.packed.size() == 1);
    CHECK(chain.report.skipped.size() == 2);
}

void KeepsNormalsThatAPrimvarOverrides() {
    const std::string text = Strip(40, "normals", "vertex");
    const Packed packed(text.substr(0, text.size() - 1) +
                        "normal3f[] primvars:normals = [(1, 0, 0)] (interpolation = \"constant\")\n}");
    CHECK(packed.Get<VtVec3fArray>("/M.normals").size() == 120);
    CHECK(packed.Get<VtVec3fArray>("/M.primvars:normals").size() == 1);
}

void KeepsSmallOrUniqueArraysFlat() {
    const Packed packed(MeshText(R"(
    normal3f[] normals = [(0, 0, 1), (0, 1, 0), (1, 0, 0), (1, 1, 0), (0, 1, 1)]
    texCoord2f[] primvars:st = [(0, 0), (1, 1), (2, 2), (3, 3)] (interpolation = "vertex")
    int[] primvars:st:indices = [0, 1, 2, 3, 0]
)"));
    CHECK(packed.Has("/M.normals"));
    CHECK(!packed.Has("/M.primvars:normals"));
}

void IsStable() {
    const Packed once(Strip(40, "normals", "vertex"));
    std::string first, second;
    once.result->ExportToString(&first);
    const SdfLayerRefPtr again = SdfLayer::CreateAnonymous(".usda");
    again->TransferContent(once.result);
    PackLayer(again);
    again->ExportToString(&second);
    CHECK(first == second);
}

void KeepsTheRestOfTheScene() {
    const Packed packed(R"((
    defaultPrim = "World"
    metersPerUnit = 0.01
    upAxis = "Z"
)
def Xform "World" {
    double3 xformOp:translate.timeSamples = { 0: (0, 0, 0), 1: (1, 2, 3) }
    uniform token[] xformOpOrder = ["xformOp:translate"]
    def Material "Mat" {}
    def Mesh "M" (prepend apiSchemas = ["MaterialBindingAPI"]) {)" + kBody + R"(
        rel material:binding = </World/Mat>
        uniform token orientation = "leftHanded"
        bool doubleSided = 1
        def GeomSubset "Part" {
            uniform token elementType = "face"
            uniform token familyName = "materialBind"
            int[] indices = [1]
            rel material:binding = </World/Mat>
        }
    }
})");
    CHECK(packed.report.packed.size() == 1);  // VerifyLayer compared everything else.
}

void LeavesUnsupportedMeshesUntouched() {
    const std::string quad = R"(def Mesh "M" {
        uniform token subdivisionScheme = "none"
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [3, 2, 1, 0]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]
    })";
    Untouched(quad, "not triangles");
    Untouched("def Mesh \"M\" {\nint[] faceVertexCounts = [3]\n}", "catmullClark");
    Untouched("def Mesh \"M\" {\nuniform token subdivisionScheme = \"none\"\n}", "no usable value");
    Untouched(R"(def Mesh "M" {
        uniform token subdivisionScheme = "none"
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0, 1, 7]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0)]
    })", "outside its points");
    Untouched(MeshText("normal3f[] normals.timeSamples = { 0: [(0, 0, 1)] }\n"), "animated");
    Untouched(MeshText("texCoord2f[] primvars:st = [(0, 0)] (interpolation = \"vertex\")\n"),
              "has 1 values where the mesh needs 5");
    Untouched(MeshText("int[] userProperties:ids = [4, 3, 2, 1, 0]\n"), "userProperties:ids");
    Untouched(MeshText("float primvars:a = 1 (interpolation = \"vertex\")\n"), "not an array");
    Untouched(MeshText("rel skel:blendShapeTargets = </M/Smile>\n"), "blend shapes");
    Untouched(MeshText("def GeomSubset \"S\" {\nuniform token elementType = \"point\"\n}\n"), "subset S");
    Untouched("def \"R\" (references = @missing.usda@) {" + MeshText("") + "}", "arcs on /R");
    Untouched("def \"R\" (active = false) {" + MeshText("") + "}", "/R is inactive");
    Untouched("(subLayers = [@missing.usda@])\n" + MeshText(""), "sublayers");
    Untouched("def \"R\" (variantSets = \"v\") {\nvariantSet \"v\" = {\n\"a\" {\n" + MeshText("") +
              "}\n}\n}", "inside a variant");
}

void HandlesInternalReferences() {
    const std::string prototype = "def \"P\" {" + MeshText("") + "}\n";
    const std::string instance = "def \"I\" (references = </P>) { over \"M\" {";
    // An instance that only places or colors the mesh does not care about its vertices.
    const Packed packed(prototype + instance +
                        "color3f[] primvars:displayColor = [(1, 0, 0)] (interpolation = \"constant\")\n"
                        "}\n}");
    CHECK(packed.report.packed.size() == 1);
    CHECK(packed.Get<VtVec3fArray>("/I/M.points").size() == 3);
    Untouched(prototype + instance +
              "texCoord2f[] primvars:st = [(0, 0), (1, 1), (2, 2), (3, 3), (4, 4)] ("
              "interpolation = \"vertex\")\n}\n}", "/I/M.primvars:st overrides");
    Untouched(prototype + instance + "uniform token subdivisionScheme = \"loop\"\n}\n}",
              "/I/M.subdivisionScheme overrides");
    Untouched(prototype + instance + "int[] userProperties:ids = [4, 3, 2, 1, 0]\n}\n}",
              "/I/M.userProperties:ids overrides");
    Untouched(prototype + instance + "rel skel:blendShapeTargets = </P>\n}\n}", "blend shapes");
    Untouched(prototype + "def \"I\" (prepend references = [</P>, @missing.usda@]) {}",
              "arcs on /I");
    // Only the instance brings the class and the prototype together.
    const std::string overrides = "class \"C\" {\nover \"M\" {\nint[] primvars:id = [0, 1, 2, 3, 4] ("
                                  "interpolation = \"vertex\")\n}\n}\n";
    Untouched(prototype + overrides + "def \"I\" (references = </P>\ninherits = </C>) {}",
              "/C/M.primvars:id overrides");
    CHECK(Packed(prototype + overrides + "def \"I\" (references = </P>) {}\n"
                 "def \"J\" (inherits = </C>) {}").report.packed.size() == 1);
    // Through another prototype, and from a variant that is not selected.
    Untouched(prototype + "def \"Q\" {\ndef \"N\" (references = </P>) {}\n}\n"
              "def \"I\" (references = </Q>\nvariantSets = \"v\") {\nvariantSet \"v\" = {\n\"a\" {\n"
              "over \"N\" {\nover \"M\" {\npoint3f[] points = []\n}\n}\n}\n}\n}",
              "}N/M.points overrides");
    // Arcs and variants that do not touch the mesh do not matter.
    CHECK(Packed("class \"C\" {\ndouble radius = 1\n}\ndef \"W\" (inherits = </C>\nvariantSets = \"v\") {\n"
                 "variantSet \"v\" = {\n\"a\" {\nover \"M\" {\ntoken visibility = \"invisible\"\n}\n}\n}\n" +
                 MeshText("") + "}").report.packed.size() == 1);
}

void KeepsSingleValuesOverIndexedUvs() {
    const std::string mesh = Strip(40, "normals", "vertex");
    for (const char* value : {"texCoord2f[] primvars:st = [(0.25, 0.75)]",
                              "normal3f[] primvars:normals = [(0, 0, 1)]"}) {
        Untouched(mesh + "\ndef Mesh \"I\" (references = </M>) {\n" + std::string(value) +
                  " (interpolation = \"constant\")\n}", "overrides its vertex data", 2);
    }
}

void AcceptsWhatDoesNotDependOnVertices() {
    for (const char* extra : {
             "prepend rel bar = </B>", "rel bar = None", "delete rel bar = </B>",
             "prepend float inputs:a.connect = </B.x>", "float userProperties:a = nan",
             "float userProperties:b.timeSamples = { 0: nan }",
             "color3f[] primvars:displayColor.timeSamples = { 0: [(1, 0, 0)], 1: [(0, 1, 0)] }",
             "float primvars:fade.timeSamples = { 0: 1 }", "float primvars:a = 1"}) {
        try {
            CHECK(Packed(MeshText(std::string(extra) + "\n")).report.packed.size() == 1);
        } catch (const std::runtime_error& error) {
            throw std::runtime_error(std::string(extra) + ": " + error.what());
        }
    }
}

void KeepsTheIndexOfUnauthoredValues() {
    const Packed packed(MeshText(R"(
    texCoord2f[] primvars:st = [(0, 0), (0.5, 0.5), (0.1, 0.2)] (
        interpolation = "vertex"
        unauthoredValuesIndex = 0
    )
    int[] primvars:st:indices = [0, 1, 1, 1, 2]
)"));
    CHECK((packed.Get<VtVec2fArray>("/M.primvars:st")[0] == GfVec2f(0, 0)));
    CHECK((packed.Get<VtIntArray>("/M.primvars:st:indices") == VtIntArray{2, 1, 0}));
}

void VerifierCatches(const char* what,
                     const std::function<void(const SdfLayerRefPtr&)>& damage) {
    const Packed packed("def Xform \"X\" {\ndouble radius = 1\n}\n" +
                        Strip(40, "normals", "faceVarying"));
    damage(packed.result);
    try {
        VerifyLayer(packed.source, packed.result, packed.report.packed);
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error(std::string("the verifier missed ") + what);
}

template <class Array>
void Change(const SdfLayerRefPtr& layer, const char* path,
            const std::function<void(Array*)>& change) {
    const SdfAttributeSpecHandle attr = layer->GetAttributeAtPath(SdfPath(path));
    CHECK(attr);
    Array value = attr->GetDefaultValue().Get<Array>();
    change(&value);
    attr->ClearDefaultValue();  // Sdf would ignore a change from 0.0 to -0.0.
    CHECK(attr->SetDefaultValue(VtValue(value)));
}

void VerifierCatchesDamage() {
    const auto swapIndices = [](VtIntArray* v) { std::swap((*v)[0], (*v)[1]); };
    const auto nudge = [](auto* v) { (*v)[0][1] = std::nextafter((*v)[0][1], 9.0f); };
    // A rotated triangle keeps its winding but not its corner order.
    VerifierCatches("swapped corners",
                    [&](auto& l) { Change<VtIntArray>(l, "/M.faceVertexIndices", swapIndices); });
    VerifierCatches("a rotated triangle",
                    [&](auto& l) { Change<VtIntArray>(l, "/M.faceVertexIndices",
        [](VtIntArray* v) { std::rotate(v->begin(), v->begin() + 1, v->begin() + 3); }); });
    VerifierCatches("a moved point",
                    [&](auto& l) { Change<VtVec3fArray>(l, "/M.points", nudge); });
    VerifierCatches("a changed normal",
                    [&](auto& l) { Change<VtVec3fArray>(l, "/M.primvars:normals", nudge); });
    VerifierCatches("swapped UV indices",
                    [&](auto& l) { Change<VtIntArray>(l, "/M.primvars:st:indices", swapIndices); });
    VerifierCatches("a lost sign of zero",
                    [&](auto& l) { Change<VtVec2fArray>(l, "/M.primvars:st",
        [](VtVec2fArray* v) { for (GfVec2f& uv : *v) uv[1] = 0.0f; }); });
    VerifierCatches("a changed attribute",
                    [](auto& l) {
        l->GetAttributeAtPath(SdfPath("/X.radius"))->SetDefaultValue(VtValue(2.0)); });
    VerifierCatches("a missing prim",
                    [](auto& l) { l->RemoveRootPrim(l->GetPrimAtPath(SdfPath("/X"))); });
    VerifierCatches("missing normals",
                    [](auto& l) {
        const SdfPrimSpecHandle mesh = l->GetPrimAtPath(SdfPath("/M"));
        mesh->RemoveProperty(mesh->GetPropertyAtPath(SdfPath("/M.primvars:normals"))); });
}

}  // namespace

int main() {
    int failures = 0;
#define RUN(test)                                                 \
    try {                                                         \
        test();                                                   \
        std::printf("ok   " #test "\n");                          \
    } catch (const std::exception& error) {                       \
        std::printf("FAIL " #test ": %s\n", error.what());        \
        ++failures;                                               \
    }
    RUN(OrdersAndCleansVertices)
    RUN(KeepsVerticesApartThatDifferInAnyStream)
    RUN(RemapsEveryStream)
    RUN(IndexesUvsAndNormals)
    RUN(MovesSignedZeros)
    RUN(KeepsEqualArraysWithOtherZerosApart)
    RUN(KeepsNormalsThatAPrimvarOverrides)
    RUN(KeepsSmallOrUniqueArraysFlat)
    RUN(IsStable)
    RUN(KeepsTheRestOfTheScene)
    RUN(LeavesUnsupportedMeshesUntouched)
    RUN(HandlesInternalReferences)
    RUN(KeepsSingleValuesOverIndexedUvs)
    RUN(AcceptsWhatDoesNotDependOnVertices)
    RUN(KeepsTheIndexOfUnauthoredValues)
    RUN(VerifierCatchesDamage)
    return failures != 0;
}
