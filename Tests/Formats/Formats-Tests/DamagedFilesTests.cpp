#include "FormatsTests.h"

#include <Core/Filesystem/File.h>
#include <Core/Image/ImageView.h>
#include <Core/Math/Math.h>
#include <Core/Math/Random.h>
#include <Core/Memory/Memory.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Platform/PlatformMisc.h>
#include <FormatAlembic/Alembic.h>
#include <FormatAlembic/AlembicSchemas.h>
#include <FormatBMP/BMP.h>
#include <FormatDDS/DDS.h>
#include <FormatFBX/FBX.h>
#include <FormatFBX/FBXScene.h>
#include <FormatGIF/GIF.h>
#include <FormatGLTF/GLTF.h>
#include <FormatJPEG/JPEG.h>
#include <FormatMaterialX/MaterialX.h>
#include <FormatOBJ/OBJ.h>
#include <FormatOpenEXR/OpenEXR.h>
#include <FormatOpenVDB/OpenVDB.h>
#include <FormatPIC/PIC.h>
#include <FormatPNG/PNG.h>
#include <FormatPNM/PNM.h>
#include <FormatPSD/PSD.h>
#include <FormatRadiance/Radiance.h>
#include <FormatTGA/TGA.h>
#include <FormatTIFF/TIFF.h>
#include <FormatUSD/USD.h>
#include <FormatUSD/USDSkel.h>

#include "TestCommon/TestMacros.h"

// How many damaged copies of each file are read, which DXR_DAMAGE_ROUNDS raises for a longer run
static constexpr int32 DEFAULT_ROUNDS = 6;

// A size damaged into more pixels than this is one a file can truly have, too slow to decode here
static constexpr int64 MAX_PIXELS = 1ll << 22;

// The layers and surfaces decoded of a file, as damage can count them in the thousands
static constexpr int32 MAX_IMAGES = 16;

// The objects, values and other parts read of a model file, for the same reason
static constexpr int32 MAX_PARTS = 4096;

// The part of a file most of the damage goes to, where its headers are
static constexpr int64 HEADER_BYTES = 1024;

// Reads a file, returning false with an error when it's refused. Neither is a failure: only what a refusal must say is checked
using DamagedReader = bool (*)(const TArray64<uint8>& Bytes, FString& OutError);

struct FDamagedFormat
{
    const CHAR_T* Directory;
    const CHAR_T* Extension;
    DamagedReader Read;
};

template<typename FormatType, typename ImageType>
static bool ReadImage(const TArray64<uint8>& Bytes, FString& OutError)
{
    ImageType Header;
    if (!FormatType::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, Header, OutError))
    {
        return false;
    }

    ImageType Image;
    return int64(Header.Width) * Header.Height > MAX_PIXELS || FormatType::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, Image, OutError);
}

static bool ReadGIF(const TArray64<uint8>& Bytes, FString& OutError)
{
    FGIFImage Header;
    if (!GIF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), false, 0, Header, OutError))
    {
        return false;
    }

    FGIFImage Image;
    return int64(Header.Width) * Header.Height > MAX_PIXELS || GIF::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), true, 0, Image, OutError);
}

// The composite, then each layer, one of which is enough: a document may have been saved without a composite
static bool ReadPSD(const TArray64<uint8>& Bytes, FString& OutError)
{
    const uint64 Size      = static_cast<uint64>(Bytes.Size());
    int32        NumLayers = 1;
    bool         bRead     = false;
    for (int32 Layer = -1; Layer < NumLayers; ++Layer)
    {
        FPSDImage Header;
        if (PSD::Read(Bytes.Data(), Size, false, Header, OutError, Layer))
        {
            FPSDImage Image;
            bRead     = int64(Header.Width) * Header.Height > MAX_PIXELS || PSD::Read(Bytes.Data(), Size, true, Image, OutError, Layer) || bRead;
            NumLayers = Math::Max(NumLayers, Math::Min(Header.Layers.Size(), MAX_IMAGES));
        }
    }

    return bRead;
}

static bool ReadDDS(const TArray64<uint8>& Bytes, FString& OutError)
{
    FDDSFile File;
    if (!DDS::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, OutError))
    {
        return false;
    }

    for (int32 Index = 0; Index < Math::Min(File.Surfaces.Size(), MAX_IMAGES); ++Index)
    {
        const FDDSSurface& Surface = File.Surfaces[Index];
        TArray64<float>    Colors;
        if (int64(Surface.Width) * Surface.Height * Surface.Depth <= MAX_PIXELS && !DDS::DecodeSurface(File, Index, Colors, OutError))
        {
            return false;
        }
    }

    return true;
}

static bool ReadEXR(const TArray64<uint8>& Bytes, FString& OutError)
{
    FEXRFile File;
    if (!OpenEXR::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, OutError))
    {
        return false;
    }

    // As the texture factory does: deep parts composited, then every picture as floats
    for (FEXRImage& Part : File.Parts)
    {
        if (Part.Header.Type == EEXRPartType::DeepScanline || Part.Header.Type == EEXRPartType::DeepTiled)
        {
            FEXRImage Flat;
            if (!OpenEXR::Flatten(Part, Flat, OutError))
            {
                return false;
            }

            Part = ::Move(Flat);
        }

        FMatrix3 ToRec709;
        OpenEXR::GetRec709Matrix(Part.Header, ToRec709);
    }

    for (const FEXRLayer& Layer : OpenEXR::FindLayers(File))
    {
        const FEXRLevel& Level = File.Parts[Layer.PartIndex].Levels[0];
        if (int64(Level.Width) * Level.Height <= MAX_PIXELS)
        {
            TArray64<float> Colors;
            OpenEXR::GetLayerColors(File, Layer, 0, Colors);
        }
    }

    return true;
}

// Reads of a file's parts, each of which has to give its part or say why it doesn't
struct FPartReads
{
    FString Error;
    bool    bNamed = true;

    void Check(bool bRead)
    {
        bNamed = bNamed && (bRead || !Error.IsEmpty());
        Error.Clear();
    }

    bool Finish(FString& OutError) const
    {
        if (!bNamed)
        {
            OutError.Clear();
        }

        return bNamed;
    }
};

// Every object read as what its class says it is, and geometry as each kind of it
static bool ReadFBX(const TArray64<uint8>& Bytes, FString& OutError)
{
    FFBXDocument    Document;
    FFBXScene       Scene;
    TArray64<uint8> Copy = Bytes;
    if (!Document.Read(::Move(Copy), OutError) || !Scene.Read(Document, OutError))
    {
        return false;
    }

    FPartReads Parts;
    for (int32 Object = 0; Object < Math::Min(Scene.GetNumObjects(), MAX_PARTS); ++Object)
    {
        const FString& Class = Scene.GetObjectAt(Object).Class;
        if (Class == TEXT("Geometry"))
        {
            FFBXMesh   Mesh;
            const bool bMesh = Scene.ReadMesh(Object, Mesh, Parts.Error);
            Parts.Check(bMesh);
            for (int32 Index = 0; bMesh && Index < Mesh.Elements.Size(); ++Index)
            {
                TArray<double> Values;
                Parts.Check(FFBXScene::ResolveElement(Mesh, Mesh.Elements[Index], EFBXMapping::ByPolygonVertex, Values, Parts.Error));
            }

            for (int32 Edge = 0; bMesh && Edge < Mesh.Edges.Size(); ++Edge)
            {
                int32 First  = 0;
                int32 Second = 0;
                FFBXScene::GetEdgePoints(Mesh, Edge, First, Second);
            }

            FFBXShape        Shape;
            FFBXLine         Line;
            FFBXNurbsCurve   Curve;
            FFBXNurbsSurface Surface;
            Parts.Check(Scene.ReadShape(Object, Shape, Parts.Error));
            Parts.Check(Scene.ReadLine(Object, Line, Parts.Error));
            Parts.Check(Scene.ReadNurbsCurve(Object, Curve, Parts.Error));
            Parts.Check(Scene.ReadNurbsSurface(Object, Surface, Parts.Error));
        }
        else if (Class == TEXT("Model"))
        {
            const FDoubleMatrix World    = Scene.ComputeWorldTransform(Object);
            const bool          bVisible = Scene.IsVisible(Object);
            UNREFERENCED_VARIABLE(World);
            UNREFERENCED_VARIABLE(bVisible);
        }
        else if (Class == TEXT("AnimationCurve"))
        {
            FFBXCurve Curve;
            Parts.Check(Scene.ReadCurve(Object, Curve, Parts.Error));
            const double Value = FFBXScene::EvaluateCurve(Curve, 0, Scene.GetTimeUnitsPerSecond());
            UNREFERENCED_VARIABLE(Value);
        }
        else if (Class == TEXT("Deformer"))
        {
            FFBXSkin                    Skin;
            FFBXCluster                 Cluster;
            const FFBXBlendShapeChannel Channel = Scene.ReadBlendShapeChannel(Object);
            Parts.Check(Scene.ReadSkin(Object, Skin, Parts.Error));
            Parts.Check(Scene.ReadCluster(Object, Cluster, Parts.Error));
            UNREFERENCED_VARIABLE(Channel);
        }
        else if (Class == TEXT("Pose"))
        {
            FFBXPose Pose;
            Parts.Check(Scene.ReadPose(Object, Pose, Parts.Error));
        }
        else if (Class == TEXT("Video"))
        {
            TArray64<uint8> Content;
            Scene.ReadVideoContent(Object, Content);
        }
    }

    return Parts.Finish(OutError);
}

// Every accessor both ways, and every image that's in the file
static bool ReadGLTF(const TArray64<uint8>& Bytes, FString& OutError)
{
    FGLTFDocument Document;
    if (!GLTF::Read(Bytes.Data(), Bytes.Size(), Document, OutError) || !GLTF::LoadBuffers(Document, FString(), OutError))
    {
        return false;
    }

    FPartReads Parts;
    for (int32 Index = 0; Index < Math::Min(Document.Accessors.Size(), MAX_PARTS); ++Index)
    {
        TArray<float>  Floats;
        TArray<uint32> Indices;
        Parts.Check(GLTF::ReadFloats(Document, Index, GLTF::GetNumComponents(Document.Accessors[Index].Type), Floats, Parts.Error));
        Parts.Check(GLTF::ReadIndices(Document, Index, Indices, Parts.Error));
    }

    uint32 Sum = 0;
    for (const FGLTFImage& Image : Document.Images)
    {
        const uint8* const Data = Image.BufferView >= 0 ? GLTF::GetBufferViewData(Document, Image.BufferView) : nullptr;
        for (int64 Byte = 0; Data && Byte < Document.BufferViews[Image.BufferView].ByteLength; ++Byte)
        {
            Sum += Data[Byte];
        }
    }

    UNREFERENCED_VARIABLE(Sum);
    return Parts.Finish(OutError);
}

static bool ReadOBJ(const TArray64<uint8>& Bytes, FString& OutError)
{
    FOBJModel Model;
    return OBJ::Read(reinterpret_cast<const ANSICHAR*>(Bytes.Data()), Bytes.Size(), Model, OutError);
}

static bool ReadMTL(const TArray64<uint8>& Bytes, FString& OutError)
{
    TArray<FOBJMaterial> Materials;
    TArray<FString>      Warnings;
    return OBJ::ReadMaterials(reinterpret_cast<const ANSICHAR*>(Bytes.Data()), Bytes.Size(), Materials, Warnings, OutError);
}

static bool ReadMaterialX(const TArray64<uint8>& Bytes, FString& OutError)
{
    const FString      Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/MaterialX");
    FMaterialXDocument Document;
    return FMaterialXDocument::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), { Fixtures, Fixtures + TEXT("/sub") }, Document, OutError);
}

// Writes a file for a reader that only opens them by name
static bool WriteScratch(const CHAR_T* Name, const TArray64<uint8>& Bytes, FString& OutPath)
{
    OutPath = File::MakeAbsolute(TEXT("DamagedFilesTests.Scratch")) + TEXT("/") + Name;
    return File::WriteFile(OutPath, Bytes.Data(), Bytes.Size());
}

// A layer composed as a stage's root, every value of it looked at and its attributes evaluated between their samples
static bool ReadStage(const CHAR_T* Name, const TArray64<uint8>& Bytes, FString& OutError)
{
    FString         Path;
    FUSDLayer       Stage;
    TArray<FString> Warnings;
    if (!WriteScratch(Name, Bytes, Path))
    {
        OutError.Clear();
        return false;
    }

    if (!USD::Compose(Path, Stage, Warnings, OutError))
    {
        return false;
    }

    FPartReads Parts;
    for (int32 Index = 0; Index < Math::Min(Stage.Specs.Size(), MAX_PARTS); ++Index)
    {
        const FUSDSpec& Spec = Stage.Specs[Index];
        for (const FUSDField& Field : Spec.Fields)
        {
            for (int32 Element = 0; Element < Math::Min(USD::GetNumElements(Field.Value) * USD::GetNumComponents(Field.Value.Type), MAX_PARTS); ++Element)
            {
                const double Component = USD::GetComponent(Field.Value, Element);
                UNREFERENCED_VARIABLE(Component);
            }
        }

        FUSDValue Value;
        USD::GetValueAtTime(Spec, 1.5, Value);

        FUSDSkeleton    Skeleton;
        FUSDSkinBinding Binding;
        if (USDSkel::ReadSkeleton(Stage, Spec.Path, Skeleton, Parts.Error))
        {
            TArray<FDoubleMatrix> Transforms;
            Parts.Error.Clear();
            Parts.Check(USDSkel::ComputeSkinningTransforms(Stage, Skeleton, 1.5, Transforms, Parts.Error));
        }
        else
        {
            Parts.Check(false);
        }

        USDSkel::GetBinding(Stage, Spec.Path, 1.5, Binding, Warnings);
    }

    return Parts.Finish(OutError);
}

static bool ReadUSDA(const TArray64<uint8>& Bytes, FString& OutError)
{
    return ReadStage(TEXT("layer.usda"), Bytes, OutError);
}

static bool ReadUSDC(const TArray64<uint8>& Bytes, FString& OutError)
{
    return ReadStage(TEXT("layer.usdc"), Bytes, OutError);
}

static bool ReadUSDZ(const TArray64<uint8>& Bytes, FString& OutError)
{
    return ReadStage(TEXT("package.usdz"), Bytes, OutError);
}

// Every property's first and last samples, and every object as each schema
static bool ReadAlembic(const TArray64<uint8>& Bytes, FString& OutError)
{
    FString         Path;
    FAlembicArchive Archive;
    if (!WriteScratch(TEXT("archive.abc"), Bytes, Path))
    {
        OutError.Clear();
        return false;
    }

    if (!Archive.Open(Path, OutError))
    {
        return false;
    }

    FPartReads Parts;
    for (int32 Index = 0; Index < Math::Min(Archive.GetNumProperties(), MAX_PARTS); ++Index)
    {
        const FAlembicProperty& Property = Archive.GetProperty(Index);
        for (uint32 Sample : { 0u, Property.NumSamples - 1 })
        {
            if (Property.Type == EAlembicPropertyType::Compound || Property.NumSamples == 0)
            {
                continue;
            }

            TArray64<uint8> Values;
            TArray<uint64>  Dimensions;
            TArray<FString> Strings;
            if (Property.DataType == EAlembicDataType::String || Property.DataType == EAlembicDataType::WideString)
            {
                Parts.Check(Archive.ReadStrings(Index, Sample, Strings, Dimensions, Parts.Error));
            }
            else
            {
                Parts.Check(Archive.ReadSampleAs(Index, Sample, EAlembicDataType::Float64, Values, Dimensions, Parts.Error));
            }
        }
    }

    const FAlembicSampleSelector Last = FAlembicSampleSelector::AtIndex(1);
    for (int32 Object = 0; Object < Math::Min(Archive.GetNumObjects(), MAX_PARTS); ++Object)
    {
        FAlembicXform       Xform;
        FDoubleMatrix       World;
        FAlembicPolyMesh    Mesh;
        FAlembicSubD        SubD;
        FAlembicNuPatch     Patch;
        FAlembicCurves      Curves;
        FAlembicPoints      Points;
        FAlembicCamera      Camera;
        FAlembicLight       Light;
        FAlembicMaterial    Material;
        FAlembicSurfaceMesh Surface;
        switch (AlembicSchemas::GetSchema(Archive, Object))
        {
            case EAlembicSchema::Xform:
                Parts.Check(AlembicSchemas::ReadXform(Archive, Object, Last, Xform, Parts.Error));
                Parts.Check(AlembicSchemas::ComputeWorldTransform(Archive, Object, Last, World, Parts.Error));
                break;

            case EAlembicSchema::PolyMesh:
                Parts.Check(AlembicSchemas::ReadPolyMesh(Archive, Object, Last, Mesh, Parts.Error));
                break;

            case EAlembicSchema::SubD:
                Parts.Check(AlembicSchemas::ReadSubD(Archive, Object, Last, SubD, Parts.Error) && AlembicSchemas::RefineSubD(SubD, 1, Surface, Parts.Error));
                break;

            case EAlembicSchema::NuPatch:
                Parts.Check(AlembicSchemas::ReadNuPatch(Archive, Object, Last, Patch, Parts.Error) && AlembicSchemas::TessellateNuPatch(Patch, 2, Surface, Parts.Error));
                break;

            case EAlembicSchema::Curves:
                Parts.Check(AlembicSchemas::ReadCurves(Archive, Object, Last, Curves, Parts.Error));
                break;

            case EAlembicSchema::Points:
                Parts.Check(AlembicSchemas::ReadPoints(Archive, Object, Last, Points, Parts.Error));
                break;

            case EAlembicSchema::Camera:
                Parts.Check(AlembicSchemas::ReadCamera(Archive, Object, Last, Camera, Parts.Error));
                break;

            case EAlembicSchema::Light:
                Parts.Check(AlembicSchemas::ReadLight(Archive, Object, Last, Light, Parts.Error));
                break;

            case EAlembicSchema::Material:
                Parts.Check(AlembicSchemas::ReadMaterial(Archive, Object, Material, Parts.Error));
                break;

            default:
                break;
        }
    }

    return Parts.Finish(OutError);
}

// Every grid's tree and values, and a point grid's arrays decoded
static bool ReadOpenVDB(const TArray64<uint8>& Bytes, FString& OutError)
{
    FString      Path;
    FOpenVDBFile Volume;
    if (!WriteScratch(TEXT("volume.vdb"), Bytes, Path))
    {
        OutError.Clear();
        return false;
    }

    if (!Volume.Open(Path, OutError))
    {
        return false;
    }

    FPartReads Parts;
    for (int32 Index = 0; Index < Math::Min(Volume.GetGrids().Size(), MAX_IMAGES); ++Index)
    {
        FOpenVDBTransform Transform;
        FOpenVDBTree      Tree;
        FOpenVDBPoints    Points;
        const bool        bGrid = Volume.ReadGrid(Index, Transform, Tree, Parts.Error);
        Parts.Check(bGrid);
        if (!bGrid)
        {
            continue;
        }

        int64 NumActive = 0;
        int32 Min[3];
        int32 Max[3];
        OpenVDB::CountActiveVoxels(Tree, NumActive, Min, Max);
        if (!Volume.GetGrids()[Index].GridType.Contains(TEXT("ptdataidx")))
        {
            Parts.Check(Volume.ReadValues(Index, Tree, Parts.Error));
            continue;
        }

        const bool bPoints = Volume.ReadPoints(Index, Tree, Points, Parts.Error);
        Parts.Check(bPoints);
        for (int32 Leaf = 0; bPoints && Leaf < Math::Min(Points.Leaves.Size(), MAX_PARTS); ++Leaf)
        {
            const FOpenVDBPointDescriptor& Descriptor = Points.Descriptors[Points.Leaves[Leaf].Descriptor];
            for (int32 Attribute = 0; Attribute < Descriptor.Attributes.Size(); ++Attribute)
            {
                TArray64<uint8> Values;
                Parts.Check(OpenVDB::DecodePointArray(Descriptor.Attributes[Attribute], Points.Leaves[Leaf].Arrays[Attribute], Values, Parts.Error));
            }
        }
    }

    return Parts.Finish(OutError);
}

// A few bytes or 32-bit words changed, mostly near the start and mostly to values at the ends of what they can hold, or the end cut off
static TArray64<uint8> Damage(const TArray64<uint8>& Bytes, FRandom& Random)
{
    TArray64<uint8> Damaged = Bytes;
    if (Random.RandInt(0, 7) == 0)
    {
        Damaged.Resize(Random.RandInt(0, Bytes.Size() - 1));
        return Damaged;
    }

    static constexpr uint8 EDGES[] = { 0x00, 0x01, 0x7F, 0x80, 0xFE, 0xFF };
    const int64 NumChanges = Random.RandInt(1, 4);
    for (int64 Change = 0; Change < NumChanges; ++Change)
    {
        const int64 Range    = Random.RandInt(0, 3) == 0 ? Damaged.Size() : Math::Min(Damaged.Size(), HEADER_BYTES);
        const int64 Position = Random.RandInt(0, Range - 1);
        const int64 Kind     = Random.RandInt(0, 3);
        if (Kind == 0)
        {
            Damaged[Position] = static_cast<uint8>(Random.Rand() >> 32);
        }
        else if (Kind == 1)
        {
            Damaged[Position] = EDGES[Random.RandInt(0, ARRAY_COUNT(EDGES) - 1)];
        }
        else if (Kind == 2)
        {
            Damaged[Position] ^= static_cast<uint8>(1 << Random.RandInt(0, 7));
        }
        else
        {
            // A whole word of one byte, or a little- or big-endian number a little either side of 2^31 or 0
            const uint32 Word      = Random.RandInt(0, 1) == 0 ? EDGES[Random.RandInt(0, ARRAY_COUNT(EDGES) - 1)] * 0x01010101u : (Random.RandInt(0, 1) == 0 ? 0x80000000u : 0u) + static_cast<uint32>(Random.RandInt(-2, 2));
            const bool   bBigEnded = Random.RandInt(0, 1) == 0;
            for (int64 Byte = 0; Byte < 4 && Position + Byte < Damaged.Size(); ++Byte)
            {
                Damaged[Position + Byte] = static_cast<uint8>(Word >> (8 * (bBigEnded ? 3 - Byte : Byte)));
            }
        }
    }

    return Damaged;
}

// Reads a file, which has to be read or refused as it is, and its damaged copies, each of which has to be read or refused with a reason
static bool ReadDamaged(const FString& Name, const TArray64<uint8>& Bytes, DamagedReader Read, int32 NumRounds, bool bRefused = false)
{
    if (NumRounds > DEFAULT_ROUNDS)
    {
        LOG_INFO("Damaging %s", *Name);
    }

    // The same copies in every run and build
    uint32 Seed = 2166136261u;
    for (int32 Index = 0; Index < Name.Length(); ++Index)
    {
        Seed = (Seed ^ static_cast<uint32>(Name[Index])) * 16777619u;
    }

    FString Error;
    if (Read(Bytes, Error) == bRefused || (bRefused && Error.IsEmpty()))
    {
        LOG_ERROR("%s is %s as it is: %s", *Name, bRefused ? TEXT("read, or refused without saying why,") : TEXT("refused"), *Error);
        return false;
    }

    FRandom Random(Seed);
    for (int32 Round = 0; Round < NumRounds; ++Round)
    {
        // Its own allocation of exactly its size, so a read past its end is one past the memory's too
        const TArray64<uint8> Damaged = Damage(Bytes, Random);
        Error.Clear();
        if (!Read(Damaged, Error) && Error.IsEmpty())
        {
            LOG_ERROR("%s's damaged copy %d is refused without saying why", *Name, Round);
            return false;
        }
    }

    return true;
}

// Damages every file of a format's fixtures, those named being ones that are refused as they are
static bool ReadDamagedFixtures(const FDamagedFormat& Format, int32 NumRounds, const TArray<FString>& Refused = {})
{
    TArray<FString> Paths;
    const FString   Directory = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/") + Format.Directory;
    bool            bRead     = File::IterateDirectoryTree(Directory, [&](const FString& Path, bool bIsDirectory)
    {
        if (!bIsDirectory && Path.EndsWith(Format.Extension))
        {
            Paths.Add(Path);
        }

        return true;
    });

    if (!bRead || Paths.IsEmpty())
    {
        LOG_ERROR("There are no %s files in %s", Format.Extension, *Directory);
        return false;
    }

    for (const FString& Path : Paths)
    {
        const FString           Name = File::ExtractFilename(Path);
        TArray64<uint8>         Bytes;
        TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Path);
        bRead = Handle && File::ReadFile(Handle.Get(), Bytes) && ReadDamaged(Name, Bytes, Format.Read, NumRounds, Refused.Contains(Name)) && bRead;
    }

    return bRead;
}

// A Radiance picture of run-length encoded scanlines
static TArray64<uint8> MakeRadiance()
{
    const ANSICHAR  Header[] = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\nEXPOSURE=2\n\n-Y 6 +X 40\n";
    TArray64<uint8> Bytes;
    Bytes.Append(reinterpret_cast<const uint8*>(Header), sizeof(Header) - 1);
    for (int32 Row = 0; Row < 6; ++Row)
    {
        Bytes.Append({ 2, 2, 0, 40 });
        for (int32 Component = 0; Component < 4; ++Component)
        {
            // A run of 30 and 10 as they are
            Bytes.Append({ 128 + 30, static_cast<uint8>(128 + Row) });
            Bytes.Add(10);
            for (int32 Value = 0; Value < 10; ++Value)
            {
                Bytes.Add(static_cast<uint8>(120 + Value + Component));
            }
        }
    }

    return Bytes;
}

bool DamagedFiles_Test()
{
    TEST_BEGIN();

    FString Setting;
    int32   NumRounds = DEFAULT_ROUNDS;
    if (FPlatformMisc::GetEnvironmentVariable(TEXT("DXR_DAMAGE_ROUNDS"), Setting) && !Setting.IsEmpty())
    {
        TEST_EXPECT(TTypeFromString<int32>::FromString(Setting, NumRounds));
    }

    TEST_SECTION(TEXT("Copies of every image fixture with bytes changed or the end cut off are read or refused with a reason"));
    {
        const FDamagedFormat Formats[] =
        {
            { TEXT("BMP"),  TEXT(".bmp"), ReadImage<BMP, FBMPImage>   },
            { TEXT("EXR"),  TEXT(".exr"), ReadEXR                     },
            { TEXT("GIF"),  TEXT(".gif"), ReadGIF                     },
            { TEXT("JPEG"), TEXT(".jpg"), ReadImage<JPEG, FJPEGImage> },
            { TEXT("PNM"),  TEXT(".pic"), ReadImage<PIC, FPICImage>   },
            { TEXT("PNM"),  TEXT(".pam"), ReadImage<PNM, FPNMImage>   },
            { TEXT("PNM"),  TEXT(".pbm"), ReadImage<PNM, FPNMImage>   },
            { TEXT("PNM"),  TEXT(".pfm"), ReadImage<PNM, FPNMImage>   },
            { TEXT("PNM"),  TEXT(".pgm"), ReadImage<PNM, FPNMImage>   },
            { TEXT("PNM"),  TEXT(".ppm"), ReadImage<PNM, FPNMImage>   },
            { TEXT("PSD"),  TEXT(".psb"), ReadPSD                     },
            { TEXT("PSD"),  TEXT(".psd"), ReadPSD                     },
            { TEXT("TGA"),  TEXT(".tga"), ReadImage<TGA, FTGAImage>   },
            { TEXT("TIFF"), TEXT(".tif"), ReadImage<TIFF, FTIFFImage> },
        };

        for (const FDamagedFormat& Format : Formats)
        {
            TEST_EXPECT(ReadDamagedFixtures(Format, NumRounds));
        }
    }

    TEST_SECTION(TEXT("So are copies of every model, scene, volume and material fixture, each part of what's read giving its values or a reason"));
    {
        const FDamagedFormat Formats[] =
        {
            { TEXT("Alembic"),   TEXT(".abc"),  ReadAlembic   },
            { TEXT("FBX"),       TEXT(".fbx"),  ReadFBX       },
            { TEXT("GLTF"),      TEXT(".glb"),  ReadGLTF      },
            { TEXT("MaterialX"), TEXT(".mtlx"), ReadMaterialX },
            { TEXT("OBJ"),       TEXT(".mtl"),  ReadMTL       },
            { TEXT("OBJ"),       TEXT(".obj"),  ReadOBJ       },
            { TEXT("OpenVDB"),   TEXT(".vdb"),  ReadOpenVDB   },
            { TEXT("USD"),       TEXT(".usda"), ReadUSDA      },
            { TEXT("USD"),       TEXT(".usdc"), ReadUSDC      },
            { TEXT("USD"),       TEXT(".usdz"), ReadUSDZ      },
        };

        // MaterialX's own refusals, and the files write_damaged_crates.py and the others wrote to be refused
        const TArray<FString> Refused =
        {
            TEXT("include_cycle.mtlx"), TEXT("include_missing.mtlx"), TEXT("not_materialx.mtlx"), TEXT("upgrade_conflict.mtlx"), TEXT("compressed.usdz"), TEXT("child_name.usdc"),
            TEXT("deep.usdc"), TEXT("deep_siblings.usdc"), TEXT("deep_siblings_compressed.usdc"), TEXT("dictionary_bomb.usdc"), TEXT("lie.usdc"), TEXT("overflow.usdc"),
            TEXT("path_explosion.usdc"), TEXT("path_loop.usdc"), TEXT("path_name.usdc"), TEXT("short_codes.usdc"), TEXT("short_numbers.usdc"), TEXT("short_tokens.usdc"),
        };

        for (const FDamagedFormat& Format : Formats)
        {
            TEST_EXPECT(ReadDamagedFixtures(Format, NumRounds, Refused));
        }

        File::DeleteDirectoryTree(TEXT("DamagedFilesTests.Scratch"));
    }

    TEST_SECTION(TEXT("So are a DDS file's, a PNG's and a Radiance picture's, which have no fixtures of their own"));
    {
        TArray<uint8> Pixels;
        for (int32 Value = 0; Value < 24 * 9 * 4; ++Value)
        {
            Pixels.Add(static_cast<uint8>(Value * 7));
        }

        TArray64<uint8> Bytes;
        FString         Error;
        TEST_EXPECT(PNG::Write(FImageView(Pixels.Data(), 24, 9), Bytes, Error) && ReadDamaged(TEXT("Written.png"), Bytes, ReadImage<PNG, FPNGImage>, NumRounds * 20));
        TEST_EXPECT(ReadDamaged(TEXT("Written.hdr"), MakeRadiance(), ReadImage<Radiance, FRadianceImage>, NumRounds * 20));

        // Every fifth format of the DX10 header, as an array, a cube map or a volume with mips
        for (uint32 Format = 1; Format < 100; Format += 5)
        {
            FDDSFile File;
            File.Format    = Format;
            File.Dimension = Format % 3 == 0 ? EDDSDimension::Texture3D : EDDSDimension::Texture2D;
            File.Width     = 12;
            File.Height    = 12;
            File.Depth     = Format % 3 == 0 ? 3 : 1;
            File.NumMips   = 3;
            File.ArraySize = Format % 3 == 1 ? 2 : 1;
            File.bCube     = Format % 3 == 2;
            if (!DDS::LayOutSurfaces(File, Error))
            {
                continue;
            }

            for (int64 Index = 0; Index < File.Data.Size(); ++Index)
            {
                File.Data[Index] = static_cast<uint8>(Index * 37 + Index / 11);
            }

            TEST_EXPECT(DDS::Write(File, Bytes, Error) && ReadDamaged(FString::Printf(TEXT("Format%u.dds"), Format), Bytes, ReadDDS, NumRounds * 4));
        }
    }

    TEST_END();
}
