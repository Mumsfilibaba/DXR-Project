#include "Core/Containers/Map.h"
#include "Core/Containers/Set.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Containers/UniquePtr.h"
#include "Core/Filesystem/File.h"
#include "Core/Json/Json.h"
#include "Core/Misc/CRC.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Platform/PlatformFile.h"
#include "Core/Tasks/TaskGraph.h"
#include "Core/Tasks/Tasks.h"
#include "AssetCore/ModelImporters/FBXImporter.h"
#include "AssetCore/ModelImporters/GLTFImporter.h"
#include "AssetCore/ModelImporters/MaterialXImporter.h"
#include "AssetCore/InstanceListAsset.h"
#include "AssetCore/ModelImporters/OBJImporter.h"
#include "AssetCore/ModelImporters/USDImporter.h"
#include "AssetCore/ModelImporters/AlembicImporter.h"
#include "AssetCore/MaterialAsset.h"
#include "AssetCore/MeshAsset.h"
#include "AssetCore/ModelAssetFactory.h"
#include "AssetCore/VolumeAsset.h"

#include <cmath>

// The smallest scale an import takes, and the inverse of the largest, both of which a float holds
static constexpr double MIN_SCALE = 1.0e-30;

static constexpr const CHAR_T* MESH_FOLDER      = TEXT("Meshes/");
static constexpr const CHAR_T* MATERIAL_FOLDER  = TEXT("Materials/");
static constexpr const CHAR_T* TEXTURE_FOLDER   = TEXT("Textures/");
static constexpr const CHAR_T* INSTANCE_FOLDER  = TEXT("Instances/");
static constexpr const CHAR_T* ANIMATION_FOLDER = TEXT("Animations/");
static constexpr const CHAR_T* GEOMETRY_CACHE_FOLDER = TEXT("GeometryCaches/");

static constexpr EMaterialFlags IMPORTED_MATERIAL_FLAGS = EMaterialFlags::EnableHeight | EMaterialFlags::EnableAlpha | EMaterialFlags::EnableNormalMapping | EMaterialFlags::NormalMapPositiveY | EMaterialFlags::DoubleSided | EMaterialFlags::ForceForwardPass | EMaterialFlags::Translucent | EMaterialFlags::EnableRefraction;

// How much of a constant-topology cache's frames the weld pass keeps for the write pass, which reads the rest again
static constexpr int64 KEPT_CACHE_FRAMES_BUDGET = int64(1) << 30;

// How many caches' weld passes read ahead of the one being written when every source reads on its own, each keeping up to the budget above
static constexpr int32 MAX_WELD_PASSES_AHEAD = 2;

// How much memory the prototypes baked ahead of the one being written may take
static constexpr int64 PROTOTYPE_BAKE_BUDGET = int64(1) << 30;

static int64 GetSourceFrameBytes(const FGeometryCacheSourceFrame& Frame)
{
    const int64 Floats = int64(Frame.Positions.Size()) + Frame.Normals.Size() + Frame.UVs.Size() + Frame.Colors.Size() + Frame.Velocities.Size();
    const int64 Ints   = int64(Frame.FaceCounts.Size()) + Frame.FaceIndices.Size() + Frame.FaceSlots.Size() + Frame.NormalIndices.Size() + Frame.UVIndices.Size() + Frame.ColorIndices.Size();
    return Floats * int64(sizeof(float)) + Ints * int64(sizeof(int32));
}

// A geometry cache's first pass, for one that keeps one topology: its frames read in turn, the normals and UVs that never differ found from
// them, and the frames that fit the budget kept for the second pass, or why a frame can't be read
struct FCacheWeldPass
{
    FGeometryCacheWelder              Welder;
    TArray<FGeometryCacheSourceFrame> KeptFrames;
    TArray<FString>                   Warnings;
    FString                           FrameError;
    bool                              bRead = true;
};

static void ReadWeldPass(const FImportGeometryCache& Cache, FCacheWeldPass& Out)
{
    int64 KeptBytes = 0;
    for (uint32 Frame = 0; Cache.Desc.bConstantTopology && Out.bRead && Frame < Cache.Desc.NumFrames; ++Frame)
    {
        TRACE_SCOPE(TEXT("Cache: weld pass frame"));
        FGeometryCacheSourceFrame SourceFrame;
        Out.bRead = Cache.Source->ReadFrame(static_cast<int32>(Frame), SourceFrame, Out.Warnings, Out.FrameError);
        Out.Welder.AddFrame(SourceFrame);

        const int64 FrameBytes = GetSourceFrameBytes(SourceFrame);
        if (Out.bRead && Out.KeptFrames.Size() == static_cast<int32>(Frame) && KeptBytes + FrameBytes <= KEPT_CACHE_FRAMES_BUDGET)
        {
            KeptBytes += FrameBytes;
            Out.KeptFrames.Add(::Move(SourceFrame));
        }
    }
}

// A warning not given already, as a cache's frames repeat what its first frame warned of
static void AddWarningOnce(FAssetImportContext& Context, const FString& Warning)
{
    if (!Context.GetWarnings().Contains(Warning))
    {
        Context.AddWarning(Warning);
    }
}

class FAssetNames
{
public:
    FString Add(const CHAR_T* Folder, const FString& Name)
    {
        const FString Base      = FString(Folder) + FModelAssetFactory::MakeFileName(Name);
        FString       Candidate = Base;

        // Numbers count on from the last the name was given, so thousands of one name don't each try them all
        int32& Suffix = NextSuffixes.FindOrAdd(Base.ToLower(), 2);
        while (Used.Contains(Candidate.ToLower()))
        {
            Candidate = FString::Printf(TEXT("%s_%d"), *Base, Suffix++);
        }

        Used.Add(Candidate.ToLower());
        return Candidate;
    }

private:
    TSet<FString>        Used;
    TMap<FString, int32> NextSuffixes;
};

// The names an enum setting takes, in the enum's order
static constexpr const CHAR_T* UP_AXIS_NAMES[] = { TEXT("Source"), TEXT("Y"), TEXT("Z") };
static constexpr const CHAR_T* NORMALS_NAMES[] = { TEXT("Import"), TEXT("Compute"), TEXT("SmoothingGroups") };

// An enum setting by one of its names, ignoring case
template<typename EnumType, int32 NumNames>
static bool ReadName(const FJsonValue& Object, const CHAR_T* Name, const CHAR_T* const (&Names)[NumNames], EnumType& OutValue, FString& OutError)
{
    const FJsonValue* Value = Object.IsObject() ? Object.Find(Name) : nullptr;
    FString           Text;
    if (!Value)
    {
        return true;
    }

    for (int32 Index = 0; Index < NumNames && Value->TryGetString(Text); ++Index)
    {
        if (Text.Equals(Names[Index], EStringCaseType::NoCase))
        {
            OutValue = static_cast<EnumType>(Index);
            return true;
        }
    }

    FString List;
    for (int32 Index = 0; Index < NumNames; ++Index)
    {
        List += FString::Printf(TEXT("%s%s"), Index == 0 ? TEXT("") : Index + 1 == NumNames ? TEXT(" or ") : TEXT(", "), Names[Index]);
    }

    OutError = FString::Printf(TEXT("%s isn't %s"), Name, *List);
    return false;
}

// The turn standing a Z-up space up, for row vectors: its +Z to +Y and its +Y to -Z, as OpenUSD and FBX turn a Z-up file
static FMatrix4 MakeZUpTurn()
{
    FMatrix4 Turn = FMatrix4::Identity();
    Turn.M[1][1] = 0.0f;
    Turn.M[1][2] = -1.0f;
    Turn.M[2][1] = 1.0f;
    Turn.M[2][2] = 0.0f;
    return Turn;
}

// A material's source texture slots, as warnings name them
static constexpr const CHAR_T* SOURCE_TEXTURE_NAMES[] = { TEXT("base colour"), TEXT("normal"), TEXT("specular"), TEXT("emissive"), TEXT("ambient occlusion"), TEXT("roughness"),
                                                       TEXT("metallic"), TEXT("alpha mask"), TEXT("translucency"), TEXT("transmission"), TEXT("height") };
static_assert(ARRAY_COUNT(SOURCE_TEXTURE_NAMES) == EMaterialTexture::Count, "Name every source texture slot");

static bool GetTextureUsage(const FImportMaterial& Material, EMaterialTexture::Type SourceTexture, ETextureUsage& OutUsage)
{
    switch (SourceTexture)
    {
        case EMaterialTexture::Diffuse:  OutUsage = ETextureUsage::Color;  return true;
        case EMaterialTexture::Normal:   OutUsage = ETextureUsage::Normal; return true;
        case EMaterialTexture::Emissive: OutUsage = ETextureUsage::Color;  return true;
        case EMaterialTexture::Height:   OutUsage = ETextureUsage::Single; return true;
        case EMaterialTexture::Translucency: OutUsage = ETextureUsage::Color; return true;
        default: break;
    }

    bool bRouted  = false;
    bool bOnlyRed = true;

    for (const FMaterialSourceRoute& Route : Material.Routes)
    {
        if (Route.IsRouted() && Route.Texture == SourceTexture)
        {
            bRouted  = true;
            bOnlyRed = bOnlyRed && Route.Channel == ETextureChannel::R;
        }
    }

    OutUsage = bOnlyRed ? ETextureUsage::Single : ETextureUsage::Mask;
    return bRouted;
}

// The alpha test a texture's opacity takes for the materials reading it: the value its channel is tested at, from 0 to 1, and whether only
// when it comes out clean, as the Auto blend mode masks a material then, or with enough of it clear, as alpha a source didn't declare counts
struct FTextureAlphaTest
{
    float Cutoff     = 0.0f;
    int32 Channel    = -1;
    bool  bWhenClean = false;
    bool  bWhenClear = false;
    bool  bConflict  = false;
};

// Where a material alpha-tests its opacity, as the material built below will: masked by its source, or blended by its source and masked by
// the blend mode, always or (Auto, at an opacity factor of 1) when the texture is clean, or reading opacity from a texture of its own. The
// test passes where the texture times the opacity factor reaches 0.5, and the factor a mask gets is scaled by 0.5 over its cutoff
static FTextureAlphaTest GetAlphaTest(const FImportMaterial& Material, const FModelImportSettings& Settings)
{
    const FMaterialSourceRoute& Route  = Material.Routes[EMaterialScalar::Opacity];
    const float                 Factor = Math::Max(Material.Opacity, 1.0e-3f);
    FTextureAlphaTest           Test;
    if (Material.Transmission > 0.0f || !Route.IsRouted() || Route.bInvert)
    {
        return Test;
    }

    Test.Channel = static_cast<int32>(Route.Channel);
    if (IsEnumFlagSet(Material.MaterialFlags, EMaterialFlags::EnableAlpha))
    {
        Test.Cutoff = Math::Min(0.5f / Factor, 1.0f);
    }
    else if (Material.bAlphaBlend || (Settings.bAlphaFromBaseColor && Material.bAlphaFromBaseColor))
    {
        const bool bMask = Settings.bBlendAsMask || Settings.BlendMode == EModelBlendMode::Mask;
        Test.bWhenClean = !bMask && Settings.BlendMode == EModelBlendMode::Auto && Material.Opacity >= 1.0f;
        Test.bWhenClear = !Material.bAlphaBlend;
        Test.Cutoff     = bMask || Test.bWhenClean ? Math::Min(Settings.BlendMaskCutoff / Factor, 1.0f) : 0.0f;
    }
    else if (Route.Texture != EMaterialTexture::Diffuse)
    {
        Test.Cutoff = Math::Min(0.5f / Factor, 1.0f);
    }

    return Test;
}

// A material without its textures keeps its factors; emission, transmission and opacity a texture gives go with it, as their factor alone
// would light, clear or cut away all of a surface the texture marks parts of
static void LeaveOutTextures(FImportMaterial& Material)
{
    const auto IsTextured = [&Material](int32 Slot)
    {
        bool bTiled = false;
        for (const FImportUDIMTile& Tile : Material.UDIMTiles)
        {
            bTiled = bTiled || Tile.Slot == Slot;
        }

        return Material.Textures[Slot] >= 0 || bTiled;
    };

    if (IsTextured(EMaterialTexture::Emissive))
    {
        Material.EmissiveColor = FVector3(0.0f, 0.0f, 0.0f);
    }

    if (IsTextured(EMaterialTexture::Transmission))
    {
        Material.Transmission = 0.0f;
    }

    const FMaterialSourceRoute& Opacity = Material.Routes[EMaterialScalar::Opacity];
    if (Opacity.IsRouted() && IsTextured(Opacity.Texture))
    {
        Material.bAlphaBlend          = Material.Opacity < 1.0f;
        Material.bAlphaFromBaseColor  = false;
        Material.MaterialFlags       &= ~EMaterialFlags::EnableAlpha;
    }

    for (int32& Texture : Material.Textures)
    {
        Texture = -1;
    }

    for (FMaterialSourceRoute& Route : Material.Routes)
    {
        Route = FMaterialSourceRoute();
    }

    Material.UDIMTiles.Clear();
}

// Whether a material blends with its base colour's alpha though its source declares no transparency: asked to, and with enough of the
// texture clear, as its build measured
static bool IsAlphaFromBaseColor(const FImportMaterial& Material, const FModelImportSettings& Settings, const TArray<FTextureAlpha>& Alphas)
{
    const FMaterialSourceRoute& Route   = Material.Routes[EMaterialScalar::Opacity];
    const int32                 Texture = Route.IsRouted() ? Material.Textures[Route.Texture] : -1;
    return Settings.bAlphaFromBaseColor && Material.bAlphaFromBaseColor && Texture >= 0 &&
        Alphas[Texture].Clear[static_cast<int32>(Route.Channel)] > FTextureAssetFactory::MinClearAlphaShare;
}

// A node's mesh baked with Transform and appended to a combined mesh, its materials becoming the combined mesh's slots once each
static void AppendBakedMesh(const FImportScene& Scene, int32 NodeIndex, const FMatrix4& Transform, const TArray<FAssetRef>& MaterialRefs, TArray<int32>& InOutMaterialSlots, FMeshAssetData& InOutMesh)
{
    FMeshData    Placed     = ImportScenes::BakeNodeMesh(Scene, NodeIndex, Transform);
    const uint32 BaseVertex = static_cast<uint32>(InOutMesh.Mesh.Vertices.Size());
    const uint32 BaseIndex  = static_cast<uint32>(InOutMesh.Mesh.Indices.Size());

    // A part with colours gives the combined mesh them; the other parts' vertices are white
    InOutMesh.Mesh.VertexAttributes |= Placed.VertexAttributes;
    InOutMesh.Mesh.Vertices.Append(Placed.Vertices);
    for (uint32 Index : Placed.Indices)
    {
        InOutMesh.Mesh.Indices.Add(Index + BaseVertex);
    }

    if (Placed.SubMeshes.IsEmpty())
    {
        FSubMesh& Whole = Placed.SubMeshes.Emplace();
        Whole.VertexCount = static_cast<uint32>(Placed.Vertices.Size());
        Whole.IndexCount  = static_cast<uint32>(Placed.Indices.Size());
    }

    for (FSubMesh SubMesh : Placed.SubMeshes)
    {
        SubMesh.BaseVertex += BaseVertex;
        SubMesh.StartIndex += BaseIndex;

        const int32 MaterialIndex = SubMesh.MaterialIndex;
        if (MaterialIndex >= 0 && InOutMaterialSlots[MaterialIndex] < 0)
        {
            InOutMaterialSlots[MaterialIndex] = InOutMesh.MaterialSlots.Size();

            FMeshAssetSlot& Slot = InOutMesh.MaterialSlots.Emplace();
            Slot.Name     = Scene.Materials[MaterialIndex].Name;
            Slot.Material = MaterialRefs[MaterialIndex];
        }

        SubMesh.MaterialIndex = MaterialIndex >= 0 ? InOutMaterialSlots[MaterialIndex] : -1;
        InOutMesh.Mesh.SubMeshes.Add(SubMesh);
    }
}

// A prototype baked into one mesh in its instancer's space and serialised: its name, whether it has any triangles, its payload and the
// materials it depends on, or why it can't be written
struct FBakedPrototype
{
    FString       Name;
    bool          bEmpty   = true;
    bool          bWritten = false;
    TArray64<uint8> Payload;
    TArray<FGuid> Dependencies;
    FString       Error;
};

// A node and the nodes under it in the scene's order, from each node's children, as a node's parent comes before it
static TArray<int32> GetSubtree(const TArray<TArray<int32>>& Children, int32 Root)
{
    TArray<int32> Subtree = { Root };
    for (int32 Visited = 0; Visited < Subtree.Size(); ++Visited)
    {
        Subtree.Append(Children[Subtree[Visited]]);
    }

    Subtree.Sort();
    return Subtree;
}

// The memory a prototype's bake takes at most, its meshes counted once as the baked mesh and once more as its payload
static int64 EstimateBakedBytes(const FImportScene& Scene, const TArray<int32>& Subtree)
{
    int64 Bytes = 0;
    for (int32 NodeIndex : Subtree)
    {
        const int32 Mesh = Scene.Nodes[NodeIndex].Mesh;
        Bytes += Mesh >= 0 ? (int64(Scene.Meshes[Mesh].Vertices.Size()) * int64(sizeof(FSourceVertex)) + int64(Scene.Meshes[Mesh].Indices.Size()) * 4) * 2 : 0;
    }

    return Bytes;
}

// A prototype's subtree baked into one mesh in its instancer's space, its meshes appended in the scene's order, and serialised
static void BakePrototype(const FImportScene& Scene, const TArray<FAssetRef>& MaterialRefs, int32 InstancerIndex, int32 Root, const TArray<int32>& Subtree, FBakedPrototype& Out)
{
    TRACE_SCOPE(TEXT("Model: bake prototype"));
    const FImportInstancer& Instancer   = Scene.Instancers[InstancerIndex];
    const FMatrix4          ToInstancer = ImportScenes::GetWorldTransform(Scene, Instancer.Node).GetInverse();
    FMeshAssetData Prototype;
    Prototype.Mesh.Name = Instancer.Name + TEXT("_") + Scene.Nodes[Root].Name;
    TArray<int32> MaterialSlots;
    MaterialSlots.Reset(Scene.Materials.Size(), -1);
    for (int32 NodeIndex : Subtree)
    {
        if (Scene.Nodes[NodeIndex].Mesh >= 0)
        {
            AppendBakedMesh(Scene, NodeIndex, ImportScenes::GetWorldTransform(Scene, NodeIndex) * ToInstancer, MaterialRefs, MaterialSlots, Prototype);
        }
    }

    Out.Name   = Prototype.Mesh.Name;
    Out.bEmpty = Prototype.Mesh.Indices.IsEmpty();
    if (!Out.bEmpty)
    {
        Out.Dependencies = MeshAssets::GetDependencies(Prototype);
        Out.bWritten     = MeshAssets::Write(Prototype, Out.Payload, Out.Error);
    }
}

static TArray64<uint8> ToUtf8(const FString& Text)
{
    const TStringConversion<ANSICHAR, CHAR_T> Utf8 = StringCast<ANSICHAR>(Text);

    TArray64<uint8> Bytes;
    Bytes.Reset(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
    return Bytes;
}

bool FModelAssetFactory::ReadSettings(const FJsonValue& Value, FModelImportSettings& OutSettings, FString& OutError)
{
    if (!Value.IsNull() && !Value.IsObject())
    {
        OutError = FString(TEXT("they aren't a JSON object"));
        return false;
    }

    FModelImportSettings Settings;

    if (const FJsonValue* Mode = Value.IsObject() ? Value.Find(TEXT("Mode")) : nullptr)
    {
        FString ModeName;
        if (!Mode->TryGetString(ModeName) || !(ModeName.Equals(TEXT("Separate"), EStringCaseType::NoCase) || ModeName.Equals(TEXT("Combine"), EStringCaseType::NoCase)))
        {
            OutError = FString(TEXT("Mode isn't Separate or Combine"));
            return false;
        }

        Settings.Mode = ModeName.Equals(TEXT("Combine"), EStringCaseType::NoCase) ? EModelImportMode::Combine : EModelImportMode::Separate;
    }

    if (const FJsonValue* Nodes = Value.IsObject() ? Value.Find(TEXT("Nodes")) : nullptr)
    {
        if (!Nodes->IsArray())
        {
            OutError = FString(TEXT("Nodes isn't an array of node paths"));
            return false;
        }

        for (int32 Index = 0; Index < Nodes->Num(); ++Index)
        {
            FString Path;
            if (!(*Nodes)[Index].TryGetString(Path))
            {
                OutError = FString::Printf(TEXT("Nodes[%d] isn't a node path"), Index);
                return false;
            }

            Settings.Nodes.Add(Path);
        }
    }

    if (const FJsonValue* Selections = Value.IsObject() ? Value.Find(TEXT("VariantSelections")) : nullptr)
    {
        if (!Selections->IsObject())
        {
            OutError = FString(TEXT("VariantSelections isn't an object of variant sets and their selections"));
            return false;
        }

        for (int32 Member = 0; Member < Selections->NumMembers(); ++Member)
        {
            FString Selection;
            if (!Selections->GetMemberValue(Member).TryGetString(Selection))
            {
                OutError = FString::Printf(TEXT("VariantSelections.%s isn't a variant name"), *Selections->GetMemberName(Member));
                return false;
            }

            Settings.VariantSelections.Add(Selections->GetMemberName(Member), Selection);
        }
    }

    // KeepProxiesAndGuides, from before the purposes were apart, gives both, and their own settings win over it
    bool bProxiesAndGuides = false;
    if (!ImportSettings::ReadBool(Value, TEXT("KeepProxiesAndGuides"), bProxiesAndGuides, OutError))
    {
        return false;
    }

    Settings.bImportProxyPurpose = bProxiesAndGuides;
    Settings.bImportGuidePurpose = bProxiesAndGuides;
    if (!ImportSettings::ReadBool(Value, TEXT("ImportMeshes"), Settings.bImportMeshes, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ImportSkinnedMeshes"), Settings.bImportSkinnedMeshes, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ImportMaterials"), Settings.bImportMaterials, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ImportTextures"), Settings.bImportTextures, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ImportLights"), Settings.bImportLights, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ImportCameras"), Settings.bImportCameras, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ImportAnimations"), Settings.bImportAnimations, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ImportInstancers"), Settings.bImportInstancers, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ImportVolumes"), Settings.bImportVolumes, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ImportRenderPurpose"), Settings.bImportRenderPurpose, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ImportProxyPurpose"), Settings.bImportProxyPurpose, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ImportGuidePurpose"), Settings.bImportGuidePurpose, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ImportPayloads"), Settings.bImportPayloads, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ForceLeftHanded"), Settings.bForceLeftHanded, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("InvertAxisX"), Settings.bInvertAxisX, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("ApplyScaleFactor"), Settings.bApplyScaleFactor, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("RecalculateTangents"), Settings.bRecalculateTangents, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("FindCompanionMaps"), Settings.bFindCompanionMaps, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("KeepInvisible"), Settings.bKeepInvisible, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("SpecularMapIsORM"), Settings.bSpecularMapIsORM, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("OBJSponzaConvention"), Settings.bOBJSponzaConvention, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("AlphaFromBaseColor"), Settings.bAlphaFromBaseColor, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("SubdivisionCages"), Settings.bSubdivisionCages, OutError) ||
        !ImportSettings::ReadBool(Value, TEXT("CompressTextures"), Settings.bCompressTextures, OutError))
    {
        return false;
    }

    if (const FJsonValue* Level = Value.IsObject() ? Value.Find(TEXT("SubdivisionLevel")) : nullptr)
    {
        int64 LevelValue = 0;
        if (!Level->TryGetInt64(LevelValue) || LevelValue < 1 || LevelValue > 6)
        {
            OutError = FString(TEXT("SubdivisionLevel isn't a level from 1 to 6"));
            return false;
        }

        Settings.SubdivisionLevel = static_cast<int32>(LevelValue);
    }

    if (const FJsonValue* MaxResolution = Value.IsObject() ? Value.Find(TEXT("MaxTextureResolution")) : nullptr)
    {
        int64 Resolution = 0;
        if (!MaxResolution->TryGetInt64(Resolution) || Resolution < 0 || Resolution > 32768)
        {
            OutError = FString(TEXT("MaxTextureResolution isn't a size from 1 to 32768, or 0 for each source's size"));
            return false;
        }

        Settings.MaxTextureResolution = static_cast<int32>(Resolution);
    }

    // A convention by name: Source, PositiveY or NegativeY
    const auto ReadConvention = [&OutError](const FJsonValue& Convention, const FString& What, ENormalMapConvention& OutConvention)
    {
        FString Name;
        const bool bString = Convention.TryGetString(Name);
        if (bString && Name.Equals(TEXT("Source"), EStringCaseType::NoCase))
        {
            OutConvention = ENormalMapConvention::Source;
        }
        else if (bString && Name.Equals(TEXT("PositiveY"), EStringCaseType::NoCase))
        {
            OutConvention = ENormalMapConvention::PositiveY;
        }
        else if (bString && Name.Equals(TEXT("NegativeY"), EStringCaseType::NoCase))
        {
            OutConvention = ENormalMapConvention::NegativeY;
        }
        else
        {
            OutError = FString::Printf(TEXT("%s isn't Source, PositiveY or NegativeY"), *What);
            return false;
        }

        return true;
    };

    if (const FJsonValue* Convention = Value.IsObject() ? Value.Find(TEXT("NormalMapConvention")) : nullptr)
    {
        if (!ReadConvention(*Convention, FString(TEXT("NormalMapConvention")), Settings.NormalMapConvention))
        {
            return false;
        }
    }

    if (const FJsonValue* Conventions = Value.IsObject() ? Value.Find(TEXT("MaterialNormalMapConventions")) : nullptr)
    {
        if (!Conventions->IsObject())
        {
            OutError = FString(TEXT("MaterialNormalMapConventions isn't an object of material names and conventions"));
            return false;
        }

        for (int32 Index = 0; Index < Conventions->NumMembers(); ++Index)
        {
            const FString        Name = Conventions->GetMemberName(Index);
            ENormalMapConvention Convention;
            if (!ReadConvention(Conventions->GetMemberValue(Index), FString::Printf(TEXT("MaterialNormalMapConventions.%s"), *Name), Convention))
            {
                return false;
            }

            Settings.MaterialNormalMapConventions.Add(Name, Convention);
        }
    }

    if (const FJsonValue* Textures = Value.IsObject() ? Value.Find(TEXT("TextureSettings")) : nullptr)
    {
        if (!Textures->IsObject())
        {
            OutError = FString(TEXT("TextureSettings isn't an object of texture names and their settings"));
            return false;
        }

        for (int32 Index = 0; Index < Textures->NumMembers(); ++Index)
        {
            if (!Textures->GetMemberValue(Index).IsObject())
            {
                OutError = FString::Printf(TEXT("TextureSettings.%s isn't an object of texture settings"), *Textures->GetMemberName(Index));
                return false;
            }

            Settings.TextureSettings.Add(Textures->GetMemberName(Index), Textures->GetMemberValue(Index));
        }
    }

    if (const FJsonValue* BlendMode = Value.IsObject() ? Value.Find(TEXT("BlendMode")) : nullptr)
    {
        FString Name;
        const bool bAuto        = BlendMode->TryGetString(Name) && Name.Equals(TEXT("Auto"), EStringCaseType::NoCase);
        const bool bMask        = Name.Equals(TEXT("Mask"), EStringCaseType::NoCase);
        const bool bTranslucent = Name.Equals(TEXT("Translucent"), EStringCaseType::NoCase);
        if (!bAuto && !bMask && !bTranslucent)
        {
            OutError = FString(TEXT("BlendMode isn't Auto, Mask or Translucent"));
            return false;
        }

        Settings.BlendMode = bMask ? EModelBlendMode::Mask : bTranslucent ? EModelBlendMode::Translucent : EModelBlendMode::Auto;
    }

    if (!ImportSettings::ReadBool(Value, TEXT("BlendAsMask"), Settings.bBlendAsMask, OutError))
    {
        return false;
    }

    if (const FJsonValue* Cutoff = Value.IsObject() ? Value.Find(TEXT("BlendMaskCutoff")) : nullptr)
    {
        double CutoffValue = 0.0;
        if (!Cutoff->TryGetDouble(CutoffValue) || CutoffValue <= 0.0 || CutoffValue > 1.0)
        {
            OutError = FString(TEXT("BlendMaskCutoff isn't an opacity above 0 and at most 1"));
            return false;
        }

        Settings.BlendMaskCutoff = static_cast<float>(CutoffValue);
    }

    if (const FJsonValue* Scene = Value.IsObject() ? Value.Find(TEXT("GLTFScene")) : nullptr)
    {
        if (!Scene->TryGetString(Settings.GLTFScene))
        {
            OutError = FString(TEXT("GLTFScene isn't a scene's name or index"));
            return false;
        }
    }

    if (const FJsonValue* Stacks = Value.IsObject() ? Value.Find(TEXT("FBXAnimationStacks")) : nullptr)
    {
        if (!Stacks->IsArray())
        {
            OutError = FString(TEXT("FBXAnimationStacks isn't an array of stack names"));
            return false;
        }

        for (int32 Index = 0; Index < Stacks->Num(); ++Index)
        {
            FString Name;
            if (!(*Stacks)[Index].TryGetString(Name))
            {
                OutError = FString::Printf(TEXT("FBXAnimationStacks[%d] isn't a stack's name"), Index);
                return false;
            }

            Settings.FBXAnimationStacks.Add(Name);
        }
    }

    // Each end a time in seconds, or null for the archive's own
    const CHAR_T* const TimeNames[] = { TEXT("AlembicStartTime"), TEXT("AlembicEndTime") };
    double* const       Times[]     = { &Settings.AlembicStartTime, &Settings.AlembicEndTime };
    for (int32 Index = 0; Index < 2; ++Index)
    {
        const FJsonValue* Time = Value.IsObject() ? Value.Find(TimeNames[Index]) : nullptr;
        if (Time && !Time->IsNull() && !Time->TryGetDouble(*Times[Index]))
        {
            OutError = FString::Printf(TEXT("%s isn't a time in seconds, or null"), TimeNames[Index]);
            return false;
        }
    }

    if (Settings.AlembicStartTime > Settings.AlembicEndTime)
    {
        OutError = FString(TEXT("AlembicStartTime is after AlembicEndTime"));
        return false;
    }

    if (!ReadName(Value, TEXT("UpAxis"), UP_AXIS_NAMES, Settings.UpAxis, OutError) || !ReadName(Value, TEXT("Normals"), NORMALS_NAMES, Settings.Normals, OutError))
    {
        return false;
    }

    // A scale above 0, and an angle from 0, flat, to 180, smooth over every edge
    const CHAR_T* const NumberNames[] = { TEXT("Scale"), TEXT("NormalSmoothingAngle") };
    float* const        Numbers[]     = { &Settings.Scale, &Settings.NormalSmoothingAngle };
    for (int32 Index = 0; Index < 2; ++Index)
    {
        const FJsonValue* Number = Value.IsObject() ? Value.Find(NumberNames[Index]) : nullptr;
        double            Read   = 0.0;
        if (!Number)
        {
            continue;
        }

        const bool bInRange = Number->TryGetDouble(Read) && (Index == 0 ? Read >= MIN_SCALE && Read <= 1.0 / MIN_SCALE : Read >= 0.0 && Read <= 180.0);
        if (!bInRange)
        {
            OutError = Index == 0 ? FString(TEXT("Scale isn't a number above 0 that a float and its inverse hold")) : FString(TEXT("NormalSmoothingAngle isn't an angle from 0 to 180 degrees"));
            return false;
        }

        *Numbers[Index] = static_cast<float>(Read);
    }

    OutSettings = ::Move(Settings);
    return true;
}

FJsonValue FModelAssetFactory::WriteSettings(const FModelImportSettings& Settings)
{
    FJsonValue Nodes = FJsonValue::MakeArray();
    for (const FString& Path : Settings.Nodes)
    {
        Nodes.Add(FJsonValue(Path));
    }

    // In set order, so the same selections always write the same settings
    TArray<FString> Sets;
    for (const TPair<const FString&, const FString&>& Selection : Settings.VariantSelections)
    {
        Sets.Add(Selection.First);
    }

    Sets.SortWithPredicate([](const FString& Left, const FString& Right) { return Left.Compare(Right) < 0; });
    FJsonValue Selections = FJsonValue::MakeObject();
    for (const FString& Set : Sets)
    {
        Selections.AddMember(*Set, FJsonValue(*Settings.VariantSelections.Find(Set)));
    }

    FJsonValue Value = FJsonValue::MakeObject();
    Value.AddMember(TEXT("Mode"), FJsonValue(Settings.Mode == EModelImportMode::Combine ? TEXT("Combine") : TEXT("Separate")));
    Value.AddMember(TEXT("Nodes"), ::Move(Nodes));
    Value.AddMember(TEXT("ImportMeshes"), FJsonValue(Settings.bImportMeshes));
    Value.AddMember(TEXT("ImportSkinnedMeshes"), FJsonValue(Settings.bImportSkinnedMeshes));
    Value.AddMember(TEXT("ImportMaterials"), FJsonValue(Settings.bImportMaterials));
    Value.AddMember(TEXT("ImportTextures"), FJsonValue(Settings.bImportTextures));
    Value.AddMember(TEXT("ImportLights"), FJsonValue(Settings.bImportLights));
    Value.AddMember(TEXT("ImportCameras"), FJsonValue(Settings.bImportCameras));
    Value.AddMember(TEXT("ImportAnimations"), FJsonValue(Settings.bImportAnimations));
    Value.AddMember(TEXT("ImportInstancers"), FJsonValue(Settings.bImportInstancers));
    Value.AddMember(TEXT("ImportVolumes"), FJsonValue(Settings.bImportVolumes));
    Value.AddMember(TEXT("ForceLeftHanded"), FJsonValue(Settings.bForceLeftHanded));
    Value.AddMember(TEXT("InvertAxisX"), FJsonValue(Settings.bInvertAxisX));
    Value.AddMember(TEXT("ApplyScaleFactor"), FJsonValue(Settings.bApplyScaleFactor));
    Value.AddMember(TEXT("RecalculateTangents"), FJsonValue(Settings.bRecalculateTangents));
    Value.AddMember(TEXT("FindCompanionMaps"), FJsonValue(Settings.bFindCompanionMaps));
    Value.AddMember(TEXT("Scale"), FJsonValue(static_cast<double>(Settings.Scale)));
    Value.AddMember(TEXT("UpAxis"), FJsonValue(UP_AXIS_NAMES[static_cast<int32>(Settings.UpAxis)]));
    Value.AddMember(TEXT("Normals"), FJsonValue(NORMALS_NAMES[static_cast<int32>(Settings.Normals)]));
    Value.AddMember(TEXT("NormalSmoothingAngle"), FJsonValue(static_cast<double>(Settings.NormalSmoothingAngle)));
    Value.AddMember(TEXT("ImportRenderPurpose"), FJsonValue(Settings.bImportRenderPurpose));
    Value.AddMember(TEXT("ImportProxyPurpose"), FJsonValue(Settings.bImportProxyPurpose));
    Value.AddMember(TEXT("ImportGuidePurpose"), FJsonValue(Settings.bImportGuidePurpose));
    Value.AddMember(TEXT("ImportPayloads"), FJsonValue(Settings.bImportPayloads));
    Value.AddMember(TEXT("KeepInvisible"), FJsonValue(Settings.bKeepInvisible));
    Value.AddMember(TEXT("SpecularMapIsORM"), FJsonValue(Settings.bSpecularMapIsORM));
    Value.AddMember(TEXT("OBJSponzaConvention"), FJsonValue(Settings.bOBJSponzaConvention));
    Value.AddMember(TEXT("AlphaFromBaseColor"), FJsonValue(Settings.bAlphaFromBaseColor));
    Value.AddMember(TEXT("VariantSelections"), ::Move(Selections));
    FJsonValue Stacks = FJsonValue::MakeArray();
    for (const FString& Stack : Settings.FBXAnimationStacks)
    {
        Stacks.Add(FJsonValue(Stack));
    }

    Value.AddMember(TEXT("GLTFScene"), FJsonValue(Settings.GLTFScene));
    Value.AddMember(TEXT("FBXAnimationStacks"), ::Move(Stacks));
    Value.AddMember(TEXT("AlembicStartTime"), Settings.AlembicStartTime == TNumericLimits<double>::Lowest() ? FJsonValue() : FJsonValue(Settings.AlembicStartTime));
    Value.AddMember(TEXT("AlembicEndTime"), Settings.AlembicEndTime == TNumericLimits<double>::Max() ? FJsonValue() : FJsonValue(Settings.AlembicEndTime));
    Value.AddMember(TEXT("SubdivisionLevel"), FJsonValue(Settings.SubdivisionLevel));
    Value.AddMember(TEXT("SubdivisionCages"), FJsonValue(Settings.bSubdivisionCages));
    Value.AddMember(TEXT("CompressTextures"), FJsonValue(Settings.bCompressTextures));
    Value.AddMember(TEXT("MaxTextureResolution"), FJsonValue(Settings.MaxTextureResolution));
    const auto ConventionName = [](ENormalMapConvention Convention)
    {
        return Convention == ENormalMapConvention::PositiveY ? TEXT("PositiveY") : Convention == ENormalMapConvention::NegativeY ? TEXT("NegativeY") : TEXT("Source");
    };

    Value.AddMember(TEXT("NormalMapConvention"), FJsonValue(ConventionName(Settings.NormalMapConvention)));
    FJsonValue Conventions = FJsonValue::MakeObject();
    for (const TPair<const FString&, const ENormalMapConvention&>& Pair : Settings.MaterialNormalMapConventions)
    {
        Conventions.AddMember(*Pair.First, FJsonValue(ConventionName(Pair.Second)));
    }

    Value.AddMember(TEXT("MaterialNormalMapConventions"), ::Move(Conventions));

    // In name order, as the variant selections are
    TArray<FString> TextureNames;
    for (const TPair<const FString&, const FJsonValue&>& Texture : Settings.TextureSettings)
    {
        TextureNames.Add(Texture.First);
    }

    TextureNames.SortWithPredicate([](const FString& Left, const FString& Right) { return Left.Compare(Right) < 0; });
    FJsonValue Textures = FJsonValue::MakeObject();
    for (const FString& Name : TextureNames)
    {
        Textures.AddMember(*Name, FJsonValue(*Settings.TextureSettings.Find(Name)));
    }

    Value.AddMember(TEXT("TextureSettings"), ::Move(Textures));
    Value.AddMember(TEXT("BlendMode"), FJsonValue(Settings.BlendMode == EModelBlendMode::Mask ? TEXT("Mask") : Settings.BlendMode == EModelBlendMode::Translucent ? TEXT("Translucent") : TEXT("Auto")));
    Value.AddMember(TEXT("BlendAsMask"), FJsonValue(Settings.bBlendAsMask));
    Value.AddMember(TEXT("BlendMaskCutoff"), FJsonValue(double(Settings.BlendMaskCutoff)));
    return Value;
}

FString FModelAssetFactory::GetNodePath(const FImportScene& Scene, int32 NodeIndex)
{
    FString Path = Scene.Nodes[NodeIndex].Name;
    for (int32 Parent = Scene.Nodes[NodeIndex].Parent; Parent >= 0; Parent = Scene.Nodes[Parent].Parent)
    {
        Path = Scene.Nodes[Parent].Name + TEXT("/") + Path;
    }

    return Path;
}

FString FModelAssetFactory::MakeFileName(const FString& Name)
{
    FString Result = Name;
    for (int32 Index = 0; Index < Result.Length(); ++Index)
    {
        const CHAR_T Char = Result[Index];
        if ((Char >= 0 && Char < 32) || Char == '\\' || Char == '/' || Char == ':' || Char == '*' || Char == '?' || Char == '"' || Char == '<' || Char == '>' || Char == '|')
        {
            Result[Index] = '_';
        }
    }

    while (!Result.IsEmpty() && (Result[Result.Length() - 1] == ' ' || Result[Result.Length() - 1] == '.'))
    {
        Result = Result.SubString(0, Result.Length() - 1);
    }

    return Result.IsEmpty() ? FString(TEXT("Unnamed")) : Result;
}

FModelAssetFactory::FModelAssetFactory(const TSharedPtr<FTextureAssetFactory>& InTextureFactory)
    : TextureFactory(InTextureFactory)
    , Importers()
{
    Importers.Add(MakeSharedPtr<FOBJImporter>());
    Importers.Add(MakeSharedPtr<FFBXImporter>());
    Importers.Add(MakeSharedPtr<FGLTFImporter>());
    Importers.Add(MakeSharedPtr<FUSDImporter>());
    Importers.Add(MakeSharedPtr<FMaterialXImporter>());
    Importers.Add(MakeSharedPtr<FAlembicImporter>());
}

FModelAssetFactory::~FModelAssetFactory() = default;

const CHAR_T* FModelAssetFactory::GetName() const
{
    return TEXT("Model");
}

TArray<FString> FModelAssetFactory::GetExtensions() const
{
    return { FString(TEXT(".obj")), FString(TEXT(".fbx")), FString(TEXT(".gltf")), FString(TEXT(".glb")), FString(TEXT(".usd")), FString(TEXT(".usda")), FString(TEXT(".usdc")), FString(TEXT(".usdz")), FString(TEXT(".mtlx")), FString(TEXT(".abc")) };
}

TArray<EAssetType> FModelAssetFactory::GetAssetTypes() const
{
    return { EAssetType::Mesh, EAssetType::Material, EAssetType::Texture, EAssetType::InstanceList, EAssetType::Environment, EAssetType::Animation, EAssetType::GeometryCache,
             EAssetType::Volume, EAssetType::VolumeSequence, EAssetType::PointCloud };
}

void FModelAssetFactory::GetCompanionFiles(const FString& SourcePath, TArray<FString>& OutFiles) const
{
    IModelImporter* Importer = FindImporter(SourcePath);
    if (!Importer)
    {
        return;
    }

    FImportScene Scene;
    FString      Error;
    if (Importer->ImportFromFile(FStringView(SourcePath), EMeshImportFlags::Default, Scene, Error))
    {
        for (const FImportTexture& Texture : Scene.Textures)
        {
            if (Texture.EmbeddedData.IsEmpty() && FPlatformFile::IsFile(*Texture.SourcePath))
            {
                OutFiles.AddUnique(Texture.SourcePath);
            }
        }

        for (const FString& File : Scene.CompanionFiles)
        {
            OutFiles.AddUnique(File);
        }

        for (const FImportEnvironment& Environment : Scene.Environments)
        {
            if (EnvironmentFactory && Environment.EmbeddedData.IsEmpty() && FPlatformFile::IsFile(*Environment.SourcePath))
            {
                OutFiles.AddUnique(Environment.SourcePath);
            }
        }

        for (const FImportVolume& Volume : Scene.Volumes)
        {
            for (const FImportVolumeField& Field : Volume.Fields)
            {
                for (const FString& File : Field.SourcePaths)
                {
                    if (VolumeFactory && FPlatformFile::IsFile(*File))
                    {
                        OutFiles.AddUnique(File);
                    }
                }
            }
        }
    }
}

bool FModelAssetFactory::Import(FAssetImportContext& Context, TArray<FImportedAsset>& OutAssets, FJsonValue& OutSettings, FString& OutError)
{
    FModelImportSettings Settings;
    if (!ReadSettings(Context.GetSettings(), Settings, OutError))
    {
        OutError = FString::Printf(TEXT("the settings aren't valid: %s"), *OutError);
        return false;
    }

    // The settings are fixed from here, so each mesh, texture, instance list and cache is written as it's finished
    Context.SetUsedSettings(WriteSettings(Settings));

    IModelImporter* Importer = FindImporter(Context.GetSourcePath());
    if (!Importer)
    {
        OutError = FString(TEXT("no model importer reads it"));
        return false;
    }

    EMeshImportFlags Flags = EMeshImportFlags::None;
    if (Settings.bForceLeftHanded)
    {
        Flags |= EMeshImportFlags::ForceLeftHanded;
    }

    if (Settings.bInvertAxisX)
    {
        Flags |= EMeshImportFlags::InvertAxisX;
    }

    if (Settings.bApplyScaleFactor)
    {
        Flags |= EMeshImportFlags::ApplyScaleFactor;
    }

    if (Settings.bRecalculateTangents)
    {
        Flags |= EMeshImportFlags::RecalculateTangents;
    }

    if (Settings.bFindCompanionMaps)
    {
        Flags |= EMeshImportFlags::FindCompanionMaps;
    }

    if (Settings.Normals == EModelNormals::SmoothingGroups)
    {
        Flags |= EMeshImportFlags::NormalsFromSmoothingGroups;
    }

    if (Settings.bImportProxyPurpose)
    {
        Flags |= EMeshImportFlags::KeepProxies;
    }

    if (Settings.bImportGuidePurpose)
    {
        Flags |= EMeshImportFlags::KeepGuides;
    }

    if (Settings.bKeepInvisible)
    {
        Flags |= EMeshImportFlags::KeepInvisible;
    }

    if (Settings.bSpecularMapIsORM)
    {
        Flags |= EMeshImportFlags::SpecularMapIsORM;
    }

    if (Settings.bOBJSponzaConvention)
    {
        Flags |= EMeshImportFlags::OBJSponzaConvention;
    }

    // What the import leaves out the importer doesn't read, so its warnings are left out with it; it reads materials left out quietly, for
    // the coordinates their textures pick, and names textures left out without reading them, which the factory then leaves out
    struct FExclusion
    {
        bool             bIncluded;
        EMeshImportFlags Flag;
    };

    const FExclusion Exclusions[] =
    {
        { Settings.bImportMeshes,        EMeshImportFlags::ExcludeMeshes        },
        { Settings.bImportSkinnedMeshes, EMeshImportFlags::ExcludeSkinnedMeshes },
        { Settings.bImportMaterials,     EMeshImportFlags::ExcludeMaterials     },
        { Settings.bImportTextures,      EMeshImportFlags::ExcludeTextures      },
        { Settings.bImportLights,        EMeshImportFlags::ExcludeLights        },
        { Settings.bImportCameras,       EMeshImportFlags::ExcludeCameras       },
        { Settings.bImportAnimations,    EMeshImportFlags::ExcludeAnimations    },
        { Settings.bImportInstancers,    EMeshImportFlags::ExcludeInstancers    },
        { Settings.bImportVolumes,       EMeshImportFlags::ExcludeVolumes       },
        { Settings.bImportRenderPurpose, EMeshImportFlags::ExcludeRenderPurpose },
        { Settings.bImportPayloads,      EMeshImportFlags::ExcludePayloads      },
    };

    for (const FExclusion& Exclusion : Exclusions)
    {
        Flags |= Exclusion.bIncluded ? EMeshImportFlags::None : Exclusion.Flag;
    }

    FModelImportOptions Options;
    Options.Flags                = Flags;
    Options.VariantSelections    = Settings.VariantSelections;
    Options.SubdivisionLevel     = Settings.SubdivisionLevel;
    Options.bSubdivisionCages    = Settings.bSubdivisionCages;
    Options.GLTFScene            = Settings.GLTFScene;
    Options.FBXAnimationStacks   = Settings.FBXAnimationStacks;
    Options.AlembicStartTime     = Settings.AlembicStartTime;
    Options.AlembicEndTime       = Settings.AlembicEndTime;
    Options.NormalSmoothingAngle = Settings.NormalSmoothingAngle;

    FImportScene Scene;
    FString      ImportError;
    bool         bRead = false;
    {
        TRACE_SCOPE(TEXT("Model: read scene"));
        bRead = Importer->ImportFromFile(FStringView(Context.GetSourcePath()), Options, Scene, ImportError);
    }

    if (!bRead)
    {
        OutError = FString::Printf(TEXT("it couldn't be read: %s"), *ImportError);
        return false;
    }

    for (const FString& Warning : Scene.Warnings)
    {
        Context.AddWarning(Warning);
    }

    // The files read besides the source, named before any asset is finished, as one written ahead records them; the textures follow once
    // it's known which are built
    for (const FString& Companion : Scene.CompanionFiles)
    {
        Context.AddCompanionFile(Companion);
    }

    // Normals computed from the faces, as asked or where smoothing groups are asked for but the source has none, take tangents computed
    // from them; a geometry cache's frames keep theirs
    const bool bNoGroups = Settings.Normals == EModelNormals::SmoothingGroups && !Scene.bSmoothingGroups;
    if (bNoGroups && !Scene.Meshes.IsEmpty())
    {
        Context.AddWarning(FString::Printf(TEXT("it has no smoothing groups, so its normals are computed from the faces, smooth to %g degrees"), Settings.NormalSmoothingAngle));
    }

    if (Settings.Normals == EModelNormals::Compute || bNoGroups)
    {
        for (FMeshData& Mesh : Scene.Meshes)
        {
            Mesh.ComputeNormals(Settings.NormalSmoothingAngle);
            Mesh.CalculateTangents();
        }
    }

    // The basis the settings give: the turn from the up axis the importer stood the source up by to the one they name, in the engine's
    // mirrored space, times the scale. One that would mirror, as an FBX of left-handed axes would ask, is left out
    FMatrix4 Basis = FMatrix4::Identity();
    if (Settings.UpAxis != EModelUpAxis::Source)
    {
        FMatrix4 Mirror = FMatrix4::Identity();
        Mirror.M[2][2] = Settings.bForceLeftHanded ? -1.0f : 1.0f;
        Mirror.M[0][0] = Settings.bInvertAxisX ? -1.0f : 1.0f;
        Basis = Mirror * Scene.SourceBasis.GetInverse() * (Settings.UpAxis == EModelUpAxis::Z ? MakeZUpTurn() : FMatrix4::Identity()) * Mirror;
    }

    for (int32 Row = 0; Row < 3; ++Row)
    {
        for (int32 Column = 0; Column < 3; ++Column)
        {
            Basis.M[Row][Column] *= Settings.Scale;
        }
    }

    if (Basis.GetDeterminant() < 0.0f)
    {
        Context.AddWarning(FString::Printf(TEXT("UpAxis %s would mirror the axes it stands up by, so they're kept"), UP_AXIS_NAMES[static_cast<int32>(Settings.UpAxis)]));
    }
    else if (!(Basis == FMatrix4::Identity()))
    {
        ImportScenes::ChangeBasis(Scene, Basis);
    }

    TArray<bool> SelectedNodes;
    SelectedNodes.Reset(Scene.Nodes.Size(), Settings.Nodes.IsEmpty());

    if (!Settings.Nodes.IsEmpty())
    {
        TArray<FString> NodePaths;
        for (int32 NodeIndex = 0; NodeIndex < Scene.Nodes.Size(); ++NodeIndex)
        {
            NodePaths.Add(GetNodePath(Scene, NodeIndex));
        }

        for (const FString& Path : Settings.Nodes)
        {
            if (!NodePaths.Contains(Path))
            {
                OutError = FString::Printf(TEXT("Nodes lists '%s', which isn't a node in it"), *Path);
                return false;
            }
        }

        for (int32 NodeIndex = 0; NodeIndex < Scene.Nodes.Size(); ++NodeIndex)
        {
            const int32 Parent = Scene.Nodes[NodeIndex].Parent;
            SelectedNodes[NodeIndex] = Settings.Nodes.Contains(NodePaths[NodeIndex]) || (Parent >= 0 && SelectedNodes[Parent]);
        }
    }

    // The volumes a selected node places, and the paths of the nodes whose moves carry a selected one along: itself and those above it
    TArray<bool>  SelectedVolumes;
    TSet<FString> MovingPaths;
    SelectedVolumes.Reset(Scene.Volumes.Size(), Settings.Nodes.IsEmpty());
    if (!Settings.Nodes.IsEmpty())
    {
        TArray<bool> Carries = SelectedNodes;
        for (int32 NodeIndex = Scene.Nodes.Size() - 1; NodeIndex >= 0; --NodeIndex)
        {
            const FImportNode& Node = Scene.Nodes[NodeIndex];
            if (SelectedNodes[NodeIndex] && Node.Volume >= 0)
            {
                SelectedVolumes[Node.Volume] = true;
            }

            if (Carries[NodeIndex])
            {
                MovingPaths.Add(GetNodePath(Scene, NodeIndex));
                if (Node.Parent >= 0)
                {
                    Carries[Node.Parent] = true;
                }
            }
        }
    }

    TArray<int32> MeshOrder;
    TArray<int32> FirstNodeOfMesh;
    TArray<bool>  UsedMaterials;

    FirstNodeOfMesh.Reset(Scene.Meshes.Size(), -1);
    UsedMaterials.Reset(Scene.Materials.Size(), false);

    // Prototype nodes aren't placed: their meshes are baked per instancer below, which is selected when its node is
    TArray<bool> SelectedInstancers;
    SelectedInstancers.Reset(Scene.Instancers.Size(), false);
    for (int32 InstancerIndex = 0; InstancerIndex < Scene.Instancers.Size(); ++InstancerIndex)
    {
        const int32 InstancerNode = Scene.Instancers[InstancerIndex].Node;
        SelectedInstancers[InstancerIndex] = Settings.Mode == EModelImportMode::Separate && InstancerNode >= 0 && SelectedNodes[InstancerNode] && !Scene.Instancers[InstancerIndex].Prototypes.IsEmpty();
        if (InstancerNode >= 0 && SelectedNodes[InstancerNode] && Settings.Mode == EModelImportMode::Combine)
        {
            Context.AddWarning(FString::Printf(TEXT("'%s' places instances, which a combined mesh can't hold, so it's left out"), *Scene.Instancers[InstancerIndex].Name));
        }
    }

    // The nodes under a selected instancer's prototypes, which one pass marks as a node's parent comes before it; their meshes are baked per
    // instancer, so the scene keeps them
    TArray<bool> InSelectedPrototype;
    TArray<bool> PrototypeMeshes;
    InSelectedPrototype.Reset(Scene.Nodes.Size(), false);
    PrototypeMeshes.Reset(Scene.Meshes.Size(), false);
    for (int32 InstancerIndex = 0; InstancerIndex < Scene.Instancers.Size(); ++InstancerIndex)
    {
        for (int32 Root : Scene.Instancers[InstancerIndex].Prototypes)
        {
            InSelectedPrototype[Root] = InSelectedPrototype[Root] || SelectedInstancers[InstancerIndex];
        }
    }

    for (int32 NodeIndex = 0; NodeIndex < Scene.Nodes.Size(); ++NodeIndex)
    {
        const int32 Parent = Scene.Nodes[NodeIndex].Parent;
        InSelectedPrototype[NodeIndex] = InSelectedPrototype[NodeIndex] || (Parent >= 0 && InSelectedPrototype[Parent]);
        if (InSelectedPrototype[NodeIndex] && Scene.Nodes[NodeIndex].Mesh >= 0)
        {
            PrototypeMeshes[Scene.Nodes[NodeIndex].Mesh] = true;
        }
    }

    // A selected node's materials are used whether or not its mesh is included, so a model imported without its meshes gives its materials
    for (int32 NodeIndex = 0; NodeIndex < Scene.Nodes.Size(); ++NodeIndex)
    {
        const FImportNode& Node   = Scene.Nodes[NodeIndex];
        const bool         bBinds = Settings.bImportMaterials && (Node.bPrototype ? Node.Mesh >= 0 && InSelectedPrototype[NodeIndex] : SelectedNodes[NodeIndex]);
        for (int32 MaterialIndex : Node.Materials)
        {
            if (bBinds && MaterialIndex >= 0)
            {
                UsedMaterials[MaterialIndex] = true;
            }
        }

        if (!SelectedNodes[NodeIndex] || Node.Mesh < 0 || Node.bPrototype)
        {
            continue;
        }

        if (FirstNodeOfMesh[Node.Mesh] < 0)
        {
            FirstNodeOfMesh[Node.Mesh] = NodeIndex;
            MeshOrder.Add(Node.Mesh);
        }
    }

    // A source of materials alone, such as a .mtlx file, has each of its materials written with the textures they read
    const bool bMaterialsOnly = Scene.Nodes.IsEmpty() && Scene.Meshes.IsEmpty() && !Scene.Materials.IsEmpty();
    if (bMaterialsOnly)
    {
        UsedMaterials.Reset(Scene.Materials.Size(), Settings.bImportMaterials);
    }

    if (MeshOrder.IsEmpty() && !SelectedInstancers.Contains(true) && !UsedMaterials.Contains(true) && (Scene.Volumes.IsEmpty() || !VolumeFactory) && Scene.Animations.IsEmpty() &&
        Scene.GeometryCaches.IsEmpty() && Scene.Environments.IsEmpty())
    {
        // A scene of volumes, animations, caches or skies alone still imports them. One of cameras and lights alone has nothing to write until
        // models are assets of their own, which isn't a failure
        bool bPlacesCamerasOrLights = false;
        for (int32 NodeIndex = 0; NodeIndex < Scene.Nodes.Size(); ++NodeIndex)
        {
            const FImportNode& Node = Scene.Nodes[NodeIndex];
            bPlacesCamerasOrLights = bPlacesCamerasOrLights || (SelectedNodes[NodeIndex] && (Node.Camera >= 0 || Node.Light >= 0));
        }

        if (bPlacesCamerasOrLights)
        {
            Context.AddWarning(FString(TEXT("the nodes to import place cameras and lights alone, which a model import doesn't keep until models are assets of their own")));
            return true;
        }

        OutError = FString(TEXT("the nodes to import place nothing a model import writes"));
        return false;
    }

    // Without textures, each material used keeps what it has without them
    for (int32 MaterialIndex = 0; MaterialIndex < Scene.Materials.Size() && !Settings.bImportTextures; ++MaterialIndex)
    {
        if (UsedMaterials[MaterialIndex])
        {
            LeaveOutTextures(Scene.Materials[MaterialIndex]);
        }
    }

    // Placed beside what's written, cameras and lights have nowhere to go yet either
    int32 NumLights  = 0;
    int32 NumCameras = 0;
    for (int32 NodeIndex = 0; NodeIndex < Scene.Nodes.Size(); ++NodeIndex)
    {
        NumLights  += SelectedNodes[NodeIndex] && Scene.Nodes[NodeIndex].Light >= 0 ? 1 : 0;
        NumCameras += SelectedNodes[NodeIndex] && Scene.Nodes[NodeIndex].Camera >= 0 ? 1 : 0;
    }

    if (NumLights + NumCameras > 0)
    {
        const FString Lights  = NumLights > 0 ? FString::Printf(TEXT("%d lights"), NumLights) : FString();
        const FString Cameras = NumCameras > 0 ? FString::Printf(TEXT("%d cameras"), NumCameras) : FString();
        Context.AddWarning(FString::Printf(TEXT("the nodes to import place %s%s%s, which a model import doesn't keep until models are assets of their own"), *Lights,
                                           NumLights > 0 && NumCameras > 0 ? TEXT(" and ") : TEXT(""), *Cameras));
    }

    FAssetNames Names;

    TArray<int32> TextureUsages;
    TextureUsages.Reset(Scene.Textures.Size(), -1);
    TArray<bool> MixedUsages;
    MixedUsages.Reset(Scene.Textures.Size(), false);

    for (int32 MaterialIndex = 0; MaterialIndex < Scene.Materials.Size(); ++MaterialIndex)
    {
        if (!UsedMaterials[MaterialIndex])
        {
            continue;
        }

        const FImportMaterial& Material = Scene.Materials[MaterialIndex];
        for (int32 SourceTexture = 0; SourceTexture < EMaterialTexture::Count; ++SourceTexture)
        {
            const int32   TextureIndex = Material.Textures[SourceTexture];
            ETextureUsage Usage        = ETextureUsage::Color;

            if (TextureIndex < 0)
            {
                continue;
            }

            if (!GetTextureUsage(Material, EMaterialTexture::Type(SourceTexture), Usage))
            {
                Context.AddWarning(FString::Printf(TEXT("'%s''s %s texture '%s' feeds nothing the material reads, so it's left out"), *Material.Name, SOURCE_TEXTURE_NAMES[SourceTexture],
                                                   *Scene.Textures[TextureIndex].SourcePath));
                continue;
            }

            // A texture one material reads one channel of and another reads more of keeps them all, and its UDIM tiles are read as it is
            for (int32 Tile = -1; Tile < Material.UDIMTiles.Size(); ++Tile)
            {
                const int32 Index = Tile < 0 ? TextureIndex : Material.UDIMTiles[Tile].Texture;
                if (Index < 0 || (Tile >= 0 && Material.UDIMTiles[Tile].Slot != SourceTexture))
                {
                    continue;
                }

                const bool bChannels = (TextureUsages[Index] == int32(ETextureUsage::Single) || TextureUsages[Index] == int32(ETextureUsage::Mask)) &&
                                       (Usage == ETextureUsage::Single || Usage == ETextureUsage::Mask);
                if (TextureUsages[Index] < 0 || (TextureUsages[Index] == int32(ETextureUsage::Single) && Usage == ETextureUsage::Mask))
                {
                    TextureUsages[Index] = int32(Usage);
                }
                else if (TextureUsages[Index] != int32(Usage) && !bChannels && !MixedUsages[Index])
                {
                    // One build serves every material that reads it
                    MixedUsages[Index] = true;
                    const CHAR_T* Built = TextureAssets::GetUsageName(ETextureUsage(TextureUsages[Index]));
                    Context.AddWarning(FString::Printf(TEXT("'%s' is read as %s and as %s, so it's built as %s"), *Scene.Textures[Index].SourcePath, Built, TextureAssets::GetUsageName(Usage), Built));
                }
            }
        }
    }

    for (int32 TextureIndex = 0; TextureIndex < Scene.Textures.Size(); ++TextureIndex)
    {
        const FImportTexture& Texture = Scene.Textures[TextureIndex];
        if (TextureUsages[TextureIndex] >= 0 && Texture.EmbeddedData.IsEmpty() && FPlatformFile::IsFile(*Texture.SourcePath))
        {
            Context.AddCompanionFile(Texture.SourcePath);
        }
    }

    for (const FImportEnvironment& Environment : Scene.Environments)
    {
        const bool bSelected = Environment.Node < 0 || SelectedNodes[Environment.Node];
        if (EnvironmentFactory && bSelected && Environment.EmbeddedData.IsEmpty() && FPlatformFile::IsFile(*Environment.SourcePath))
        {
            Context.AddCompanionFile(Environment.SourcePath);
        }
    }

    for (int32 VolumeIndex = 0; VolumeIndex < Scene.Volumes.Size(); ++VolumeIndex)
    {
        for (const FImportVolumeField& Field : Scene.Volumes[VolumeIndex].Fields)
        {
            for (const FString& File : Field.SourcePaths)
            {
                if (VolumeFactory && SelectedVolumes[VolumeIndex] && FPlatformFile::IsFile(*File))
                {
                    Context.AddCompanionFile(File);
                }
            }
        }
    }

    // The textures giving a blended material's opacity, which their builds measure for the Auto blend mode, and a base colour whose alpha
    // may hold transparency the source didn't declare, measured whatever the mode to tell whether it does
    const bool   bMeasureAlpha = !Settings.bBlendAsMask && Settings.BlendMode == EModelBlendMode::Auto;
    TArray<bool> MeasuredTextures;
    MeasuredTextures.Reset(Scene.Textures.Size(), false);
    for (int32 MaterialIndex = 0; MaterialIndex < Scene.Materials.Size(); ++MaterialIndex)
    {
        const FImportMaterial&      Source    = Scene.Materials[MaterialIndex];
        const FMaterialSourceRoute& Route     = Source.Routes[EMaterialScalar::Opacity];
        const int32                 Index     = Route.IsRouted() ? Source.Textures[Route.Texture] : -1;
        const bool                  bMeasured = (bMeasureAlpha && Source.bAlphaBlend) || (Settings.bAlphaFromBaseColor && Source.bAlphaFromBaseColor);
        if (UsedMaterials[MaterialIndex] && bMeasured && Index >= 0)
        {
            MeasuredTextures[Index] = true;
        }
    }

    // Each texture's alpha test, kept only when every used material reading the texture tests the same channel alike, so a texture an opaque
    // material shows keeps its colour and mips as they are. Any slot of a material testing its opacity texture reads it alike, as the texels
    // the test hides are hidden from the whole material
    TArray<FTextureAlphaTest> AlphaTests;
    AlphaTests.Resize(Scene.Textures.Size());
    for (int32 MaterialIndex = 0; MaterialIndex < Scene.Materials.Size(); ++MaterialIndex)
    {
        if (!UsedMaterials[MaterialIndex])
        {
            continue;
        }

        const FImportMaterial&      Source  = Scene.Materials[MaterialIndex];
        const FMaterialSourceRoute& Route   = Source.Routes[EMaterialScalar::Opacity];
        const FTextureAlphaTest     Asked   = GetAlphaTest(Source, Settings);
        const int32                 Opacity = Route.IsRouted() ? Source.Textures[Route.Texture] : -1;
        for (int32 Slot = 0; Slot < EMaterialTexture::Count; ++Slot)
        {
            for (int32 Tile = -1; Tile < Source.UDIMTiles.Size(); ++Tile)
            {
                const int32 Index = Tile < 0 ? Source.Textures[Slot] : Source.UDIMTiles[Tile].Texture;
                if (Index < 0 || (Tile >= 0 && Source.UDIMTiles[Tile].Slot != Slot))
                {
                    continue;
                }

                FTextureAlphaTest& Test    = AlphaTests[Index];
                const bool         bTested = Asked.Cutoff > 0.0f && (Index == Opacity || (Tile >= 0 && Slot == Route.Texture));
                if (!bTested)
                {
                    Test.bConflict = true;
                }
                else if (Test.Channel < 0)
                {
                    const bool bConflict = Test.bConflict;
                    Test           = Asked;
                    Test.bConflict = bConflict;
                }
                else if (Test.Channel != Asked.Channel || Math::Abs(Test.Cutoff - Asked.Cutoff) > 1.0e-3f || Test.bWhenClean != Asked.bWhenClean || Test.bWhenClear != Asked.bWhenClear)
                {
                    Test.bConflict = true;
                }
            }
        }
    }

    TArray<int32>            JobTextures;
    TArray<FTextureBuildJob> Jobs;
    TArray<FString>          JobNames;
    TArray<FJsonValue>       JobKeys;
    TArray<FString>          OverriddenTextures;
    TArray<FAssetRef>        TextureRefs;
    TArray<FTextureAlpha>    Alphas;
    TextureRefs.Resize(Scene.Textures.Size());
    Alphas.Resize(Scene.Textures.Size());

    for (int32 TextureIndex = 0; TextureIndex < Scene.Textures.Size(); ++TextureIndex)
    {
        if (TextureUsages[TextureIndex] < 0)
        {
            continue;
        }

        FTextureImportSettings TextureSettings;
        TextureSettings.Usage         = ETextureUsage(TextureUsages[TextureIndex]);
        TextureSettings.bSRGB         = TextureSettings.Usage == ETextureUsage::Color && !Scene.Textures[TextureIndex].bLinear;
        TextureSettings.bCompress     = Settings.bCompressTextures;
        TextureSettings.MaxResolution = Settings.MaxTextureResolution;

        // A DDS keeps its blocks and mips here as it does imported on its own
        TextureSettings.bUseSourceMips = FTextureAssetFactory::HasSourceMips(Scene.Textures[TextureIndex].SourcePath, Scene.Textures[TextureIndex].EmbeddedData);

        const FTextureAlphaTest& Test = AlphaTests[TextureIndex];
        if (Test.Channel >= 0 && !Test.bConflict)
        {
            TextureSettings.AlphaCutoff           = Test.Cutoff;
            TextureSettings.AlphaCutoffChannel    = Test.Channel;
            TextureSettings.bAlphaCutoffWhenClean = Test.bWhenClean;
            TextureSettings.bAlphaCutoffWhenClear = Test.bWhenClear;
        }

        // Named before it's built, so the settings given to it by name replace the ones the import gives it
        const FImportTexture& Texture     = Scene.Textures[TextureIndex];
        FJsonValue            JobSettings = FTextureAssetFactory::WriteSettings(TextureSettings);
        const FString         Name        = Names.Add(TEXTURE_FOLDER, File::ExtractFilenameWithoutExtension(Texture.SourcePath));
        if (const FJsonValue* Override = Settings.TextureSettings.Find(Name))
        {
            for (int32 Member = 0; Member < Override->NumMembers(); ++Member)
            {
                JobSettings.AddMember(*Override->GetMemberName(Member), FJsonValue(Override->GetMemberValue(Member)));
            }

            OverriddenTextures.Add(Name);
        }

        // A texture another import built from the same file with the same settings, the file unchanged since, is used rather than built
        // again, with the alpha its build measured
        const FJsonValue Key = Texture.EmbeddedData.IsEmpty() ? FTextureAssetFactory::MakeBuildKey(JobSettings, MeasuredTextures[TextureIndex]) : FJsonValue();
        FJsonValue       Measured;
        if (Key.IsObject() && Context.FindBuiltAsset(EAssetType::Texture, Texture.SourcePath, Key, TextureRefs[TextureIndex], Measured))
        {
            Alphas[TextureIndex] = FTextureAssetFactory::ReadMeasured(Measured);
            continue;
        }

        FTextureBuildJob& Job = Jobs.Emplace();
        Job.SourcePath    = Texture.SourcePath;
        Job.SourceBytes   = Texture.EmbeddedData;
        Job.Settings      = ::Move(JobSettings);
        Job.bMeasureAlpha = MeasuredTextures[TextureIndex];
        JobTextures.Add(TextureIndex);
        JobNames.Add(Name);
        JobKeys.Add(Key);
    }

    // Settings for a texture the import doesn't write are kept, for a reimport that writes it again
    for (const TPair<const FString&, FJsonValue&>& Texture : Settings.TextureSettings)
    {
        if (Settings.bImportTextures && !OverriddenTextures.Contains(Texture.First))
        {
            Context.AddWarning(FString::Printf(TEXT("TextureSettings names '%s', which the import doesn't write, so they're kept for a reimport that does"), *Texture.First));
        }
    }

    // Each texture becomes an asset as soon as it's built, and is written then, so the payloads don't wait for the rest
    {
        TRACE_SCOPE(TEXT("Model: textures"));
        TextureFactory->BuildTextures(Jobs, [&](int32 JobIndex)
        {
            FTextureBuildJob& Job = Jobs[JobIndex];
            Alphas[JobTextures[JobIndex]] = Job.Alpha;
            if (!Job.Error.IsEmpty())
            {
                for (const FString& Warning : Job.Warnings)
                {
                    Context.AddWarning(Warning);
                }

                Context.AddWarning(FString::Printf(TEXT("A texture is left out: %s"), *Job.Error));
                return;
            }

            FImportedAsset& Asset = OutAssets.Emplace();
            Asset.Name      = JobNames[JobIndex];
            Asset.Type      = EAssetType::Texture;
            Asset.Guid      = Context.GetGuid(Asset.Name, Asset.Type);
            Asset.Data      = ::Move(Job.Data);
            Asset.Thumbnail = ::Move(Job.Thumbnail);
            Asset.BuiltFrom = FTextureAssetFactory::MakeBuiltFrom(Job, JobKeys[JobIndex]);
            FTextureAssetFactory::ReportBuild(Context, Job, Asset);

            TextureRefs[JobTextures[JobIndex]] = FAssetRef(Asset.Guid, Context.GetAssetPath(Asset.Name, Asset.Type));
            Context.FinishAsset(Asset);
        });
    }

    // Materials alike in their name and in everything they hold, as a USD stage that authors one for each prototype gives, are written once
    TArray<FAssetRef>    MaterialRefs;
    TMap<FString, int32> MaterialsByContent;
    MaterialRefs.Resize(Scene.Materials.Size());

    for (int32 MaterialIndex = 0; MaterialIndex < Scene.Materials.Size(); ++MaterialIndex)
    {
        if (!UsedMaterials[MaterialIndex])
        {
            continue;
        }

        const FImportMaterial& Source = Scene.Materials[MaterialIndex];

        FMaterialAssetData Material;
        Material.Info.Albedo           = FFloatColor(Source.Diffuse.X, Source.Diffuse.Y, Source.Diffuse.Z, 1.0f);
        Material.Info.AmbientOcclusion = Source.AmbientFactor;
        Material.Info.Metallic         = Source.Metallic;
        Material.Info.Roughness        = Source.Roughness;
        Material.Info.Opacity          = Source.Opacity;
        Material.Info.MaterialFlags    = Source.MaterialFlags & IMPORTED_MATERIAL_FLAGS;
        Material.bMultiplyVertexColor  = Source.bMultiplyVertexColor;
        Material.WrapU                 = Source.WrapU;
        Material.WrapV                 = Source.WrapV;
        Material.EmissiveColor         = FFloatColor(Source.EmissiveColor.X, Source.EmissiveColor.Y, Source.EmissiveColor.Z, 1.0f);
        Material.EmissiveIntensity     = Source.EmissiveIntensity;
        Material.NormalScale           = Source.NormalScale;
        Material.OcclusionStrength     = Source.OcclusionStrength;
        Material.Thickness             = Source.Thickness;
        Material.AttenuationDistance   = Source.AttenuationDistance;
        Material.AttenuationColor      = FFloatColor(Source.AttenuationColor.X, Source.AttenuationColor.Y, Source.AttenuationColor.Z, 1.0f);
        Material.Filter                = Source.Filter;

        // Light passing through is a translucent surface refracting the sky behind it by what it doesn't cover; a transmission texture
        // routes opacity inverted, so its factor stays
        Material.Info.IndexOfRefraction = Source.IndexOfRefraction;
        if (Source.Transmission > 0.0f)
        {
            const FMaterialSourceRoute& Route = Source.Routes[EMaterialScalar::Opacity];
            Material.Info.MaterialFlags      |= EMaterialFlags::Translucent | EMaterialFlags::EnableRefraction;
            Material.Info.RefractionStrength  = 1.0f;
            Material.Info.Opacity            *= Route.IsRouted() && Route.Texture == EMaterialTexture::Transmission ? 1.0f : 1.0f - Source.Transmission;
        }
        else if (Source.bAlphaBlend || IsAlphaFromBaseColor(Source, Settings, Alphas))
        {
            // Auto makes a mask of an opacity texture mostly clear or solid, or one whose alpha wasn't measured, at a factor of 1, and blends
            // the rest
            const FMaterialSourceRoute& Route   = Source.Routes[EMaterialScalar::Opacity];
            const int32                 Texture = Route.IsRouted() ? Source.Textures[Route.Texture] : -1;
            const float                 Partial = Texture >= 0 ? Alphas[Texture].Partial[static_cast<int32>(Route.Channel)] : 1.0f;
            const bool bClean = Partial <= FTextureAssetFactory::CleanAlphaShare && Source.Opacity >= 1.0f;
            const bool bMask  = Settings.bBlendAsMask || Settings.BlendMode == EModelBlendMode::Mask || (Settings.BlendMode == EModelBlendMode::Auto && bClean);

            // The alpha test passes where the opacity times its factor reaches 0.5, so a cutoff c scales the factor by 0.5 / c
            if (bMask)
            {
                Material.Info.MaterialFlags |= EMaterialFlags::EnableAlpha;
                Material.Info.Opacity       *= 0.5f / Settings.BlendMaskCutoff;
            }
            else
            {
                Material.Info.MaterialFlags |= EMaterialFlags::Translucent;
            }

            // Undeclared alpha is foliage's, cards that show from both sides, which a source without the setting can't say
            if (!Source.bAlphaBlend)
            {
                Material.Info.MaterialFlags |= EMaterialFlags::DoubleSided;
            }
        }

        EMaterialTextureSlot::Type SourceSlots[EMaterialTexture::Count];
        EMaterialTextureSlot::Type NextMaskSlot = EMaterialTextureSlot::MaskA;

        for (int32 SourceTexture = 0; SourceTexture < EMaterialTexture::Count; ++SourceTexture)
        {
            SourceSlots[SourceTexture] = EMaterialTextureSlot::Count;

            const int32 TextureIndex = Source.Textures[SourceTexture];
            if (TextureIndex < 0 || !TextureRefs[TextureIndex].IsSet())
            {
                continue;
            }

            // Emission and translucency have slots of their own, kept until the renderer takes them
            if (SourceTexture == EMaterialTexture::Emissive || SourceTexture == EMaterialTexture::Translucency)
            {
                (SourceTexture == EMaterialTexture::Emissive ? Material.EmissiveTexture : Material.TranslucencyTexture) = TextureRefs[TextureIndex];
                continue;
            }

            const FAssetRef& Texture = TextureRefs[TextureIndex];
            if (SourceTexture == EMaterialTexture::Diffuse || SourceTexture == EMaterialTexture::Normal || SourceTexture == EMaterialTexture::Height)
            {
                SourceSlots[SourceTexture] = SourceTexture == EMaterialTexture::Diffuse ? EMaterialTextureSlot::BaseColor : SourceTexture == EMaterialTexture::Normal ? EMaterialTextureSlot::Normal : EMaterialTextureSlot::Height;
                Material.Textures[SourceSlots[SourceTexture]] = Texture;
                continue;
            }

            for (int32 Slot = EMaterialTextureSlot::MaskA; Slot < NextMaskSlot; ++Slot)
            {
                if (Material.Textures[Slot] == Texture)
                {
                    SourceSlots[SourceTexture] = EMaterialTextureSlot::Type(Slot);
                }
            }

            if (SourceSlots[SourceTexture] == EMaterialTextureSlot::Count)
            {
                if (NextMaskSlot == EMaterialTextureSlot::Count)
                {
                    Context.AddWarning(FString::Printf(TEXT("'%s' uses more mask textures than a material has slots for, so '%s' is left out"), *Source.Name, *Texture.GetPath()));
                    continue;
                }

                SourceSlots[SourceTexture]  = NextMaskSlot;
                Material.Textures[NextMaskSlot] = Texture;
                NextMaskSlot = EMaterialTextureSlot::Type(NextMaskSlot + 1);
            }
        }

        if (Material.Textures[EMaterialTextureSlot::Normal].IsSet())
        {
            Material.Info.MaterialFlags |= EMaterialFlags::EnableNormalMapping;
        }

        // The convention the settings give, a material's own over every material's, or else the source's
        const ENormalMapConvention* Named      = Settings.MaterialNormalMapConventions.Find(Source.Name);
        const ENormalMapConvention  Convention = Named ? *Named : Settings.NormalMapConvention;
        if (Convention != ENormalMapConvention::Source)
        {
            Material.Info.MaterialFlags &= ~EMaterialFlags::NormalMapPositiveY;
            Material.Info.MaterialFlags |= Convention == ENormalMapConvention::PositiveY ? EMaterialFlags::NormalMapPositiveY : EMaterialFlags::None;
        }

        // A height map is marched at the material's default parallax scale, as a source's displacement is in its own units
        if (Material.Textures[EMaterialTextureSlot::Height].IsSet())
        {
            Material.Info.MaterialFlags |= EMaterialFlags::EnableHeight;
        }

        // UDIM tiles under the texture field their source texture went to; textures sharing a mask slot share their tiles
        for (const FImportUDIMTile& Tile : Source.UDIMTiles)
        {
            const bool bTranslucency = Tile.Slot == EMaterialTexture::Translucency;
            const bool bEmissive     = Tile.Slot == EMaterialTexture::Emissive;
            if (Tile.Texture < 0 || !TextureRefs[Tile.Texture].IsSet() || (!bTranslucency && !bEmissive && SourceSlots[Tile.Slot] == EMaterialTextureSlot::Count))
            {
                continue;
            }

            FMaterialUDIMTile Imported;
            Imported.Slot    = bTranslucency ? FString(TEXT("TranslucencyTexture")) : bEmissive ? FString(TEXT("EmissiveTexture")) : FString(MaterialAssets::GetTextureSlotName(SourceSlots[Tile.Slot]));
            Imported.Tile    = Tile.Tile;
            Imported.Texture = TextureRefs[Tile.Texture];
            if (!Material.UDIMTiles.Contains(Imported))
            {
                Material.UDIMTiles.Add(::Move(Imported));
            }
        }

        for (int32 Scalar = 0; Scalar < EMaterialScalar::Count; ++Scalar)
        {
            const FMaterialSourceRoute&      Route = Source.Routes[Scalar];
            const EMaterialTextureSlot::Type Slot  = Route.IsRouted() ? SourceSlots[Route.Texture] : EMaterialTextureSlot::Count;

            Material.Info.Routes[Scalar] = (Slot < EMaterialTextureSlot::Count) ? FMaterialTextureRoute(Slot, Route.Channel, Route.bInvert) : FMaterialTextureRoute();
        }

        // An opacity of a texture of its own is alpha-tested, unless the surface blends with it
        const FMaterialTextureRoute& OpacityRoute = Material.Info.Routes[EMaterialScalar::Opacity];
        if (OpacityRoute.IsRouted() && OpacityRoute.Slot != EMaterialTextureSlot::BaseColor && !IsEnumFlagSet(Material.Info.MaterialFlags, EMaterialFlags::Translucent))
        {
            Material.Info.MaterialFlags |= EMaterialFlags::EnableAlpha;
        }

        const FString Content = Source.Name + TEXT("\n") + Json::ToString(MaterialAssets::ToJson(Material), EJsonWriteFlags::None);
        if (const int32* Alike = MaterialsByContent.Find(Content))
        {
            MaterialRefs[MaterialIndex] = MaterialRefs[*Alike];
            continue;
        }

        MaterialsByContent.Add(Content, MaterialIndex);
        FImportedAsset& Asset = OutAssets.Emplace();
        Asset.Name    = Names.Add(MATERIAL_FOLDER, Source.Name);
        Asset.Type    = EAssetType::Material;
        Asset.Guid    = Context.GetGuid(Asset.Name, Asset.Type);
        Material.Guid = Asset.Guid;
        Asset.Data    = ToUtf8(Json::ToString(MaterialAssets::ToJson(Material)));

        MaterialRefs[MaterialIndex] = FAssetRef(Asset.Guid, Context.GetAssetPath(Asset.Name, Asset.Type));
    }

    const auto AddMeshAsset = [&](const FMeshAssetData& Mesh)
    {
        FImportedAsset& Asset = OutAssets.Emplace();
        Asset.Name         = Names.Add(MESH_FOLDER, Mesh.Mesh.Name);
        Asset.Type         = EAssetType::Mesh;
        Asset.Guid         = Context.GetGuid(Asset.Name, Asset.Type);
        Asset.Dependencies = MeshAssets::GetDependencies(Mesh);
        if (!MeshAssets::Write(Mesh, Asset.Data, OutError))
        {
            return false;
        }

        Context.FinishAsset(Asset);
        return true;
    };

    // Each mesh is written as it's made, taken from the scene unless a prototype bakes it later
    if (Settings.Mode == EModelImportMode::Separate)
    {
        for (int32 MeshIndex : MeshOrder)
        {
            TRACE_SCOPE(TEXT("Model: mesh"));
            const FImportNode& Node = Scene.Nodes[FirstNodeOfMesh[MeshIndex]];

            FMeshAssetData Mesh;
            Mesh.Mesh = PrototypeMeshes[MeshIndex] ? Scene.Meshes[MeshIndex] : ::Move(Scene.Meshes[MeshIndex]);

            for (int32 MaterialIndex : Node.Materials)
            {
                FMeshAssetSlot& Slot = Mesh.MaterialSlots.Emplace();
                Slot.Name     = MaterialIndex >= 0 ? Scene.Materials[MaterialIndex].Name : FString(TEXT("None"));
                Slot.Material = MaterialIndex >= 0 ? MaterialRefs[MaterialIndex] : FAssetRef();
            }

            for (FSubMesh& SubMesh : Mesh.Mesh.SubMeshes)
            {
                if (SubMesh.MaterialIndex >= Mesh.MaterialSlots.Size())
                {
                    SubMesh.MaterialIndex = -1;
                }
            }

            if (!AddMeshAsset(Mesh))
            {
                return false;
            }
        }
    }
    else if (!bMaterialsOnly && !MeshOrder.IsEmpty())
    {
        FMeshAssetData Combined;
        Combined.Mesh.Name = Context.GetImportName();

        TArray<int32> MaterialSlots;
        MaterialSlots.Reset(Scene.Materials.Size(), -1);

        for (int32 NodeIndex = 0; NodeIndex < Scene.Nodes.Size(); ++NodeIndex)
        {
            if (!SelectedNodes[NodeIndex] || Scene.Nodes[NodeIndex].Mesh < 0 || Scene.Nodes[NodeIndex].bPrototype)
            {
                continue;
            }

            AppendBakedMesh(Scene, NodeIndex, ImportScenes::GetWorldTransform(Scene, NodeIndex), MaterialRefs, MaterialSlots, Combined);
        }

        if (!AddMeshAsset(Combined))
        {
            return false;
        }
    }

    // A prototype's nodes in order, from each node's children, as a node's parent comes before it
    TArray<TArray<int32>> Children;
    if (SelectedInstancers.Contains(true))
    {
        Children.Resize(Scene.Nodes.Size());
        for (int32 NodeIndex = 0; NodeIndex < Scene.Nodes.Size(); ++NodeIndex)
        {
            if (Scene.Nodes[NodeIndex].Parent >= 0)
            {
                Children[Scene.Nodes[NodeIndex].Parent].Add(NodeIndex);
            }
        }
    }

    // Each instancer's prototypes, each baked into one mesh in the instancer's space and serialised on a worker a few ahead of the one being
    // written, and its instance list naming them; names, GUIDs and assets are made here in order, so the import is the same however the
    // workers finish. As many are baked ahead as fit the budget, each counted at its subtree's meshes twice over, baked and serialised
    TArray<TPair<int32, int32>> PrototypeJobs;
    for (int32 InstancerIndex = 0; InstancerIndex < Scene.Instancers.Size(); ++InstancerIndex)
    {
        for (int32 PrototypeRoot : SelectedInstancers[InstancerIndex] ? Scene.Instancers[InstancerIndex].Prototypes : TArray<int32>())
        {
            PrototypeJobs.Add(TPair<int32, int32>(InstancerIndex, PrototypeRoot));
        }
    }

    TArray<TUniquePtr<FBakedPrototype>> Baked;
    TArray<FTaskHandle>                 BakeTasks;
    TArray<int64>                       BakeBytes;
    Baked.Resize(PrototypeJobs.Size());
    BakeTasks.Resize(PrototypeJobs.Size());
    BakeBytes.Reset(PrototypeJobs.Size(), 0);
    int32 NextBake     = 0;
    int64 PendingBytes = 0;
    const auto LaunchBakes = [&](int32 Written)
    {
        while (NextBake < PrototypeJobs.Size())
        {
            const int32           Job       = NextBake;
            const TArray<int32>   Subtree   = GetSubtree(Children, PrototypeJobs[Job].Second);
            const int64           Estimated = EstimateBakedBytes(Scene, Subtree);
            if (NextBake > Written && PendingBytes + Estimated > PROTOTYPE_BAKE_BUDGET)
            {
                return;
            }

            ++NextBake;
            BakeBytes[Job]  = Estimated;
            PendingBytes   += Estimated;
            Baked[Job]      = MakeUniquePtr<FBakedPrototype>();
            FBakedPrototype* const Out        = Baked[Job].Get();
            const int32            Instancer  = PrototypeJobs[Job].First;
            const int32            Root       = PrototypeJobs[Job].Second;
            const auto             BakeOne    = [&Scene, &MaterialRefs, Out, Subtree, Instancer, Root]()
            {
                BakePrototype(Scene, MaterialRefs, Instancer, Root, Subtree, *Out);
            };

            if (FTaskGraph::IsInitialized())
            {
                BakeTasks[Job] = Tasks::Launch(TEXT("Model: bake prototype"), BakeOne);
            }
            else
            {
                BakeOne();
            }
        }
    };

    const auto WaitForBakes = [&]()
    {
        for (int32 Job = 0; Job < NextBake; ++Job)
        {
            BakeTasks[Job].Wait();
        }
    };

    // A prototype another instancer baked byte for byte alike is written once, as instancers referencing one asset each convert their own copy:
    // told apart by its payload's size and two CRC-32s, its whole's and its first half's, as the payload holds no name
    TMap<FString, FAssetRef> WrittenPrototypes;
    int32 Job = 0;
    for (int32 InstancerIndex = 0; InstancerIndex < Scene.Instancers.Size(); ++InstancerIndex)
    {
        if (!SelectedInstancers[InstancerIndex])
        {
            continue;
        }

        TRACE_SCOPE(TEXT("Model: instancer"));

        const FImportInstancer& Instancer = Scene.Instancers[InstancerIndex];
        FInstanceListAssetData  List;
        for (int32 Prototype = 0; Prototype < Instancer.Prototypes.Size(); ++Prototype, ++Job)
        {
            LaunchBakes(Job);
            BakeTasks[Job].Wait();
            FBakedPrototype& Result = *Baked[Job];
            PendingBytes -= BakeBytes[Job];
            if (Result.bEmpty)
            {
                List.Prototypes.Add(FAssetRef());
                Baked[Job].Reset();
                continue;
            }

            if (!Result.bWritten)
            {
                OutError = Result.Error;
                WaitForBakes();
                return false;
            }

            const FString Fingerprint = FString::Printf(TEXT("%lld:%08x:%08x"), Result.Payload.Size(), CRC32::GenerateParallel(Result.Payload.Data(), uint64(Result.Payload.Size())),
                                                        CRC32::Generate(Result.Payload.Data(), uint64(Result.Payload.Size()) / 2));
            if (const FAssetRef* Written = WrittenPrototypes.Find(Fingerprint))
            {
                List.Prototypes.Add(*Written);
                Baked[Job].Reset();
                continue;
            }

            FImportedAsset& Asset = OutAssets.Emplace();
            Asset.Name         = Names.Add(MESH_FOLDER, Result.Name);
            Asset.Type         = EAssetType::Mesh;
            Asset.Guid         = Context.GetGuid(Asset.Name, Asset.Type);
            Asset.Dependencies = ::Move(Result.Dependencies);
            Asset.Data         = ::Move(Result.Payload);
            Baked[Job].Reset();
            Context.FinishAsset(Asset);

            List.Prototypes.Add(FAssetRef(Asset.Guid, Context.GetAssetPath(Asset.Name, Asset.Type)));
            WrittenPrototypes.Add(Fingerprint, List.Prototypes.Last());
        }

        List.ProtoIndices = Instancer.ProtoIndices;
        List.Positions    = Instancer.Positions;
        List.Orientations = Instancer.Orientations;
        List.Scales       = Instancer.Scales;

        FImportedAsset& Asset = OutAssets.Emplace();
        Asset.Name         = Names.Add(INSTANCE_FOLDER, Instancer.Name);
        Asset.Type         = EAssetType::InstanceList;
        Asset.Guid         = Context.GetGuid(Asset.Name, Asset.Type);
        Asset.Dependencies = InstanceListAssets::GetDependencies(List);
        if (!InstanceListAssets::Write(List, Asset.Data, OutError))
        {
            OutError = FString::Printf(TEXT("the instances of '%s' can't be written: %s"), *Instancer.Name, *OutError);
            WaitForBakes();
            return false;
        }

        Context.FinishAsset(Asset);
    }

    // Each selected node's sky as an environment asset beside the model's, imported by the environment factory with its defaults
    for (FImportEnvironment& Environment : Scene.Environments)
    {
        if (Environment.Node >= 0 && !SelectedNodes[Environment.Node])
        {
            continue;
        }

        if (!EnvironmentFactory)
        {
            Context.AddWarning(FString::Printf(TEXT("'%s' lights the scene with '%s', which only the editor imports as an environment"), *Environment.Name, *Environment.SourcePath));
            continue;
        }

        const FString          EnvironmentName = Names.Add(TEXT("Environments/"), Environment.Name);
        FAssetImportContext    EnvironmentContext(Environment.SourcePath, Context.GetDestinationFolder(), Context.GetDestinationDirectory(), FJsonValue(), EnvironmentName);
        EnvironmentContext.SetSourceBytes(::Move(Environment.EmbeddedData));
        TArray<FImportedAsset> EnvironmentAssets;
        FJsonValue             EnvironmentSettings;
        FString                EnvironmentError;
        if (!EnvironmentFactory->Import(EnvironmentContext, EnvironmentAssets, EnvironmentSettings, EnvironmentError))
        {
            Context.AddWarning(FString::Printf(TEXT("'%s' couldn't import '%s' as an environment: %s"), *Environment.Name, *Environment.SourcePath, *EnvironmentError));
            continue;
        }

        for (const FString& Warning : EnvironmentContext.GetWarnings())
        {
            Context.AddWarning(Warning);
        }

        // The asset holds the panorama alone; the scene that places the sky will light it and turn it
        if (Environment.Intensity != 1.0f)
        {
            Context.AddWarning(FString::Printf(TEXT("'%s''s intensity of %g isn't kept by its environment asset until scenes place skies"), *Environment.Name, Environment.Intensity));
        }

        if (!(Environment.Orientation == FMatrix4::Identity()))
        {
            Context.AddWarning(FString::Printf(TEXT("'%s''s turn isn't kept by its environment asset until scenes place skies"), *Environment.Name));
        }

        for (FImportedAsset& Asset : EnvironmentAssets)
        {
            Context.RequestGuid(Asset.Name, Asset.Guid);
            OutAssets.Add(::Move(Asset));
        }
    }

    // Each file the volumes of selected nodes read imported once through the volume factory as a volume asset beside the model's, holding every
    // grid of the file; a field with a file per time sample also gets a sequence of them at the times the scene gives, playing the field's grid
    struct FVolumeFile
    {
        FString         Source;
        FAssetRef       Volume;
        TArray<FString> Grids;
    };

    TArray<FVolumeFile> VolumeFiles;
    for (int32 VolumeIndex = 0; VolumeIndex < Scene.Volumes.Size(); ++VolumeIndex)
    {
        const FImportVolume& Volume = Scene.Volumes[VolumeIndex];
        if (!SelectedVolumes[VolumeIndex])
        {
            continue;
        }

        if (!VolumeFactory)
        {
            Context.AddWarning(FString::Printf(TEXT("'%s' is a volume of %d fields in their own files, which only the editor imports, so it's left out"), *Volume.Name, Volume.Fields.Size()));
            continue;
        }

        for (const FImportVolumeField& Field : Volume.Fields)
        {
            // The volume names the grids that share a name "name[0]", "name[1]" and so on
            const FString            IndexedGrid = FString::Printf(TEXT("%s[%d]"), *Field.GridName, Math::Max(Field.GridIndex, 0));
            FVolumeSequenceAssetData Sequence;
            Sequence.FrameRate = 0.0;
            Sequence.Grid      = Field.GridIndex > 0 ? IndexedGrid : Field.GridName;
            for (int32 Sample = 0; Sample < Field.SourcePaths.Size(); ++Sample)
            {
                const FString& Source = Field.SourcePaths[Sample];
                int32 Index = VolumeFiles.FindWithPredicate([&Source](const FVolumeFile& File) { return File.Source.Equals(Source, EStringCaseType::NoCase); });
                if (Index < 0)
                {
                    // A file's own numbering doesn't pull its neighbours in: the scene says which files it reads
                    const FString VolumeName = Names.Add(TEXT("Volumes/"), File::ExtractFilenameWithoutExtension(Source));
                    FJsonValue    OneFile    = FJsonValue::MakeObject();
                    OneFile.AddMember(TEXT("Sequence"), FJsonValue(false));
                    FAssetImportContext    VolumeContext(Source, Context.GetDestinationFolder(), Context.GetDestinationDirectory(), OneFile, VolumeName);
                    TArray<FImportedAsset> VolumeAssets;
                    FJsonValue             VolumeSettings;
                    FString                VolumeError;
                    // A file of point grids alone imports as a point cloud, with no volume for the field to play. One without a volume is
                    // kept too, so another sample reading it neither tries nor warns again
                    const bool  bImported = VolumeFactory->Import(VolumeContext, VolumeAssets, VolumeSettings, VolumeError);
                    const int32 Imported  = VolumeAssets.FindWithPredicate([](const FImportedAsset& Asset) { return Asset.Type == EAssetType::Volume; });
                    Index = VolumeFiles.Size();
                    FVolumeFile& Added = VolumeFiles.Emplace();
                    Added.Source = Source;
                    if (!bImported || Imported < 0)
                    {
                        Context.AddWarning(FString::Printf(TEXT("'%s''s field '%s' couldn't import '%s': %s"), *Volume.Name, *Field.Name, *Source,
                                                           bImported ? TEXT("it has no voxel grids") : *VolumeError));
                    }
                    else
                    {
                        const FJsonValue* Grids = VolumeAssets[Imported].Details.Find(TEXT("Grids"));
                        for (int32 Grid = 0; Grids && Grid < Grids->Num(); ++Grid)
                        {
                            const FJsonValue* GridName = (*Grids)[Grid].Find(TEXT("Name"));
                            Added.Grids.Add(GridName ? GridName->GetStringOr(TEXT("")) : FString());
                        }

                        Added.Volume = FAssetRef(VolumeAssets[Imported].Guid, Context.GetAssetPath(VolumeAssets[Imported].Name, VolumeAssets[Imported].Type));
                    }

                    for (const FString& Warning : VolumeContext.GetWarnings())
                    {
                        Context.AddWarning(Warning);
                    }

                    for (FImportedAsset& Asset : VolumeAssets)
                    {
                        // What a failed import had written goes with it
                        if (!bImported)
                        {
                            FPlatformFile::DeleteFile(*Asset.DataFile);
                            continue;
                        }

                        Context.RequestGuid(Asset.Name, Asset.Guid);
                        OutAssets.Add(::Move(Asset));
                    }
                }

                if (!VolumeFiles[Index].Volume.IsSet())
                {
                    continue;
                }

                Sequence.Grid = VolumeFiles[Index].Grids.Contains(IndexedGrid) ? IndexedGrid : Sequence.Grid;

                FVolumeSequenceFrame& Frame = Sequence.Frames.Emplace();
                Frame.Frame  = Sample;
                Frame.Time   = Sample < Field.Times.Size() ? Field.Times[Sample] : 0.0;
                Frame.Volume = VolumeFiles[Index].Volume;
            }

            if (Sequence.Frames.Size() < 2)
            {
                continue;
            }

            FImportedAsset& Asset = OutAssets.Emplace();
            Asset.Name    = Names.Add(TEXT("Volumes/"), MakeFileName(Volume.Name + TEXT("_") + Field.Name));
            Asset.Type    = EAssetType::VolumeSequence;
            Asset.Guid    = Context.GetGuid(Asset.Name, Asset.Type);
            Sequence.Guid = Asset.Guid;
            const FString                             Text = Json::ToString(VolumeSequenceAssets::ToJson(Sequence));
            const TStringConversion<ANSICHAR, CHAR_T> Utf8 = StringCast<ANSICHAR>(Text);
            Asset.Data.Append(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
            for (const FVolumeSequenceFrame& Frame : Sequence.Frames)
            {
                Asset.Dependencies.AddUnique(Frame.Volume.GetGuid());
            }
        }
    }

    // Each geometry cache a selected node plays, its frames written one at a time to a file beside the assets, which the importer writes as
    // the asset's payload; a combined mesh can't play one, so it keeps only the first frame
    TArray<TPair<int32, int32>> CachesToWrite;
    for (int32 CacheIndex = 0; CacheIndex < Scene.GeometryCaches.Size(); ++CacheIndex)
    {
        int32 CacheNode = -1;
        for (int32 NodeIndex = 0; NodeIndex < Scene.Nodes.Size() && CacheNode < 0; ++NodeIndex)
        {
            CacheNode = (SelectedNodes[NodeIndex] && !Scene.Nodes[NodeIndex].bPrototype && Scene.Nodes[NodeIndex].GeometryCache == CacheIndex) ? NodeIndex : -1;
        }

        const FImportGeometryCache& Cache = Scene.GeometryCaches[CacheIndex];
        if (CacheNode < 0 || !Cache.Source)
        {
            continue;
        }

        if (Settings.Mode == EModelImportMode::Combine)
        {
            Context.AddWarning(FString::Printf(TEXT("'%s' changes over time, which a combined mesh can't, so only its first frame is imported"), *Cache.Name));
            continue;
        }

        CachesToWrite.Add(TPair<int32, int32>(CacheIndex, CacheNode));
    }

    // A cache that keeps one topology passes over its frames twice: first to find the normals and UVs that never differ, which its corners
    // then share as vertices. The frames that fit the budget are kept from the first pass, and the rest read again. While a cache is written,
    // the next ones' first passes read their frames on workers: as many as MAX_WELD_PASSES_AHEAD when every source reads on its own, else the
    // next one alone and only while the cache written reads no source, as its frames were all kept
    struct FPassAhead
    {
        TUniquePtr<FCacheWeldPass> Pass;
        FTaskHandle                Task;
    };

    TArray<FPassAhead> Ahead;
    bool               bIndependent = true;
    for (const TPair<int32, int32>& Item : CachesToWrite)
    {
        bIndependent = bIndependent && Scene.GeometryCaches[Item.First].Source->IsIndependent();
    }

    const auto WaitAhead = [&Ahead]()
    {
        for (FPassAhead& Pending : Ahead)
        {
            Pending.Task.Wait();
        }
    };

    for (int32 Item = 0; Item < CachesToWrite.Size(); ++Item)
    {
        const int32                 CacheIndex = CachesToWrite[Item].First;
        const int32                 CacheNode  = CachesToWrite[Item].Second;
        const FImportGeometryCache& Cache      = Scene.GeometryCaches[CacheIndex];

        FImportedAsset& Asset = OutAssets.Emplace();
        Asset.Name     = Names.Add(GEOMETRY_CACHE_FOLDER, Cache.Name);
        Asset.Type     = EAssetType::GeometryCache;
        Asset.Guid     = Context.GetGuid(Asset.Name, Asset.Type);
        Asset.DataFile = File::CombinePath(Context.GetDestinationDirectory(), Asset.Name + TEXT(".dxgc.tmp"));
        File::CreateDirectoryTree(File::GetDirectoryOf(Asset.DataFile));

        TUniquePtr<FCacheWeldPass> Pass;
        if (!Ahead.IsEmpty())
        {
            Ahead[0].Task.Wait();
            Pass = ::Move(Ahead[0].Pass);
            Ahead.RemoveAt(0);
        }
        else
        {
            Pass = MakeUniquePtr<FCacheWeldPass>();
            ReadWeldPass(Cache, *Pass);
        }

        const bool  bAllKept  = Cache.Desc.bConstantTopology && Pass->bRead && Pass->KeptFrames.Size() == static_cast<int32>(Cache.Desc.NumFrames);
        const int32 NumAhead  = !FTaskGraph::IsInitialized() ? 0 : bIndependent ? MAX_WELD_PASSES_AHEAD : bAllKept ? 1 : 0;
        while (Ahead.Size() < NumAhead && Item + 1 + Ahead.Size() < CachesToWrite.Size())
        {
            FPassAhead& Pending = Ahead.Emplace();
            Pending.Pass = MakeUniquePtr<FCacheWeldPass>();
            FCacheWeldPass* const             Out       = Pending.Pass.Get();
            const FImportGeometryCache* const NextCache = &Scene.GeometryCaches[CachesToWrite[Item + 1 + Ahead.Size() - 1].First];
            Pending.Task = Tasks::Launch(TEXT("Cache: weld pass"), [NextCache, Out]()
            {
                ReadWeldPass(*NextCache, *Out);
            });
        }

        FGeometryCacheWelder&              Welder     = Pass->Welder;
        TArray<FGeometryCacheSourceFrame>& KeptFrames = Pass->KeptFrames;
        FString&                           FrameError = Pass->FrameError;
        bool                               bWritten   = Pass->bRead;
        FGeometryCacheWriter Writer;
        bWritten = bWritten && Writer.Begin(Asset.DataFile, Cache.Desc, FrameError);
        for (uint32 Frame = 0; bWritten && Frame < Cache.Desc.NumFrames; ++Frame)
        {
            TRACE_SCOPE(TEXT("Cache: write pass frame"));
            FGeometryCacheSourceFrame SourceFrame;
            if (static_cast<int32>(Frame) < KeptFrames.Size())
            {
                SourceFrame = ::Move(KeptFrames[Frame]);
            }
            else
            {
                bWritten = Cache.Source->ReadFrame(static_cast<int32>(Frame), SourceFrame, Pass->Warnings, FrameError);
            }

            if (bWritten && Cache.Desc.bConstantTopology)
            {
                Welder.Apply(SourceFrame);
            }

            bWritten = bWritten && Writer.AddFrame(SourceFrame, FrameError);
        }

        for (const FString& Warning : Pass->Warnings)
        {
            AddWarningOnce(Context, Warning);
        }

        if (!bWritten || !Writer.End(FrameError))
        {
            OutError = FString::Printf(TEXT("'%s''s frames can't be written: %s"), *Cache.Name, *FrameError);
            WaitAhead();
            return false;
        }

        FJsonValue Materials = FJsonValue::MakeArray();
        for (int32 MaterialIndex : Scene.Nodes[CacheNode].Materials)
        {
            Materials.Add(FJsonValue(MaterialIndex >= 0 ? MaterialRefs[MaterialIndex].GetPath() : FString()));
            if (MaterialIndex >= 0 && MaterialRefs[MaterialIndex].GetGuid().IsValid() && !Asset.Dependencies.Contains(MaterialRefs[MaterialIndex].GetGuid()))
            {
                Asset.Dependencies.Add(MaterialRefs[MaterialIndex].GetGuid());
            }
        }

        Asset.Details = Writer.GetDetails();
        Asset.Details.AddMember(TEXT("Materials"), ::Move(Materials));
        Context.FinishAsset(Asset);
    }

    // Each animation as a stub, its metadata naming what it moves and when, until assets can hold the animation itself; with Nodes set, of
    // the nodes that move a selected one, and none that moves no such node
    const auto GetMovingNodes = [&Settings, &MovingPaths](const TArray<FString>& Paths)
    {
        FJsonValue Nodes = FJsonValue::MakeArray();
        for (const FString& Path : Paths)
        {
            if (Settings.Nodes.IsEmpty() || MovingPaths.Contains(Path))
            {
                Nodes.Add(FJsonValue(Path));
            }
        }

        return Nodes;
    };

    for (const FImportAnimation& Animation : Scene.Animations)
    {
        FJsonValue Nodes        = GetMovingNodes(Animation.AnimatedNodes);
        FJsonValue SkinnedNodes = GetMovingNodes(Animation.SkinnedNodes);
        if (!Settings.Nodes.IsEmpty() && Nodes.Num() == 0 && SkinnedNodes.Num() == 0)
        {
            continue;
        }

        FImportedAsset& Asset = OutAssets.Emplace();
        Asset.Name    = Names.Add(ANIMATION_FOLDER, Animation.Name);
        Asset.Type    = EAssetType::Animation;
        Asset.Guid    = Context.GetGuid(Asset.Name, Asset.Type);
        Asset.Details = FJsonValue::MakeObject();
        Asset.Details.AddMember(TEXT("StartTime"), FJsonValue(Animation.StartTime));
        Asset.Details.AddMember(TEXT("EndTime"), FJsonValue(Animation.EndTime));
        Asset.Details.AddMember(TEXT("AnimatedNodes"), ::Move(Nodes));
        if (!Animation.Skeleton.IsEmpty())
        {
            const auto MakeArray = [](const TArray<FString>& Strings)
            {
                FJsonValue Array = FJsonValue::MakeArray();
                for (const FString& String : Strings)
                {
                    Array.Add(FJsonValue(String));
                }

                return Array;
            };

            FJsonValue Skeleton = FJsonValue::MakeObject();
            Skeleton.AddMember(TEXT("Path"), FJsonValue(Animation.Skeleton));
            Skeleton.AddMember(TEXT("Joints"), MakeArray(Animation.SkeletonJoints));
            Asset.Details.AddMember(TEXT("Skeleton"), ::Move(Skeleton));
            Asset.Details.AddMember(TEXT("AnimatedJoints"), MakeArray(Animation.AnimatedJoints));
            Asset.Details.AddMember(TEXT("BlendShapes"), MakeArray(Animation.BlendShapes));
            Asset.Details.AddMember(TEXT("SkinnedNodes"), ::Move(SkinnedNodes));
        }
    }

    OutSettings = WriteSettings(Settings);
    return true;
}

void FModelAssetFactory::SetVolumeFactory(const TSharedPtr<IAssetFactory>& InVolumeFactory)
{
    VolumeFactory = InVolumeFactory;
}

void FModelAssetFactory::SetEnvironmentFactory(const TSharedPtr<IAssetFactory>& InEnvironmentFactory)
{
    EnvironmentFactory = InEnvironmentFactory;
}

void FModelAssetFactory::RegisterImporter(const TSharedPtr<IModelImporter>& Importer)
{
    Importers.Insert(0, Importer);
}

IModelImporter* FModelAssetFactory::FindImporter(const FString& SourcePath) const
{
    for (const TSharedPtr<IModelImporter>& Importer : Importers)
    {
        if (Importer->MatchExtenstion(FStringView(SourcePath)))
        {
            return Importer.Get();
        }
    }

    return nullptr;
}
