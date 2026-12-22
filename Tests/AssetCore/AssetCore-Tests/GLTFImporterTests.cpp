#include "GLTFImporterTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/AssetMetadata.h>
#include <AssetCore/InstanceListAsset.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/MeshAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAsset.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/ModelImporters/GLTFImporter.h>
#include <Core/Containers/StringConversion.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Platform/PlatformMisc.h>
#include <FormatPNG/PNG.h>

#include "TestCommon/TestMacros.h"

// An import's warnings other than its textures being stored uncompressed, as the tests have no compressor
static TArray<FString> GetWarningsBesidesCompression(const TArray<FString>& Warnings)
{
    TArray<FString> Others;
    for (const FString& Warning : Warnings)
    {
        if (!Warning.Contains(TEXT("stored uncompressed")))
        {
            Others.Add(Warning);
        }
    }

    return Others;
}

static bool WriteText(const FString& Filename, const FString& Text)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && File::WriteTextFile(FileHandle.Get(), Text);
}

static bool WriteBytes(const FString& Filename, const TArray<uint8>& Bytes)
{
    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForWrite(Filename);
    return FileHandle && FileHandle->Write(Bytes.Data(), static_cast<uint32>(Bytes.Size())) == Bytes.Size();
}

static bool ReadBytes(const FString& Filename, TArray<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    return FileHandle && File::ReadFile(FileHandle.Get(), OutBytes);
}

static bool ReadText(const FString& Filename, FString& OutText)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Filename);
    TArray<CHAR_T>          Text;
    if (!FileHandle || !File::ReadTextFile(FileHandle.Get(), Text))
    {
        return false;
    }

    OutText = FString(Text.Data(), static_cast<int32>(Text.Size()) - 1);
    return true;
}

// The text with its first From put back as To; false when From isn't in it
static bool ReplaceFirst(FString& InOutText, const CHAR_T* From, const CHAR_T* To)
{
    const int32 At = InOutText.Find(From);
    if (At == FString::InvalidIndex)
    {
        return false;
    }

    InOutText.Remove(At, FString(From).Length());
    InOutText.Insert(To, At);
    return true;
}

static bool ReadTextureData(const FString& DiskPath, FTextureAssetData& OutTexture)
{
    FAssetFileReader Reader;
    TArray64<uint8>  Data;
    FString          Error;
    return Reader.Open(DiskPath, Error) && Reader.ReadChunk(AssetChunk::Data, Data, Error) && TextureAssets::Read(Data, OutTexture, Error);
}

static bool BuildTextureData(const FString& SourcePath, const FJsonValue& Settings, FTextureAssetData& OutTexture)
{
    FTextureAssetFactory     Factory;
    TArray<FTextureBuildJob> Jobs;
    FString                  Error;
    Jobs.Emplace().SourcePath = SourcePath;
    Jobs[0].Settings = Settings;
    return Factory.BuildTextures(Jobs) && TextureAssets::Read(Jobs[0].Data, OutTexture, Error);
}

static bool HaveSameMips(const FTextureAssetData& A, const FTextureAssetData& B)
{
    bool bSame = A.Format == B.Format && A.Mips.Size() == B.Mips.Size();
    for (int32 Index = 0; bSame && Index < A.Mips.Size(); ++Index)
    {
        bSame = A.Mips[Index].Data.Size() == B.Mips[Index].Data.Size() && Memory::Memcmp(A.Mips[Index].Data.Data(), B.Mips[Index].Data.Data(), A.Mips[Index].Data.Size()) == 0;
    }

    return bSame;
}

static bool WritePng(const FString& Filename)
{
    TArray<uint8> Pixels;
    for (int32 Index = 0; Index < 4 * 4; ++Index)
    {
        Pixels.Append({ static_cast<uint8>(Index * 16), 200, 100, static_cast<uint8>(255 - Index * 16) });
    }

    File::CreateDirectoryTree(File::GetDirectoryOf(Filename));

    FString Error;
    return PNG::WriteFile(Filename, FImageView(Pixels.Data(), 4, 4), Error);
}

static void AppendFloats(TArray<uint8>& Buffer, std::initializer_list<float> Values)
{
    for (float Value : Values)
    {
        Buffer.Append(reinterpret_cast<const uint8*>(&Value), sizeof(float));
    }
}

static void AppendShorts(TArray<uint8>& Buffer, std::initializer_list<uint16> Values)
{
    for (uint16 Value : Values)
    {
        Buffer.Append(reinterpret_cast<const uint8*>(&Value), sizeof(uint16));
    }
}

static void PadTo4(TArray<uint8>& Buffer, uint8 Padding)
{
    while (Buffer.Size() % 4 != 0)
    {
        Buffer.Add(Padding);
    }
}

// A GLB: the header, the JSON chunk padded with spaces and the binary chunk padded with zeros
static TArray<uint8> MakeGlb(const FString& Json, TArray<uint8> Binary)
{
    TArray<uint8> Text;
    const TStringConversion<ANSICHAR, CHAR_T> Ansi = StringCast<ANSICHAR>(*Json);
    Text.Append(reinterpret_cast<const uint8*>(Ansi.Get()), Ansi.Length());
    PadTo4(Text, ' ');
    PadTo4(Binary, 0);

    const uint32 Header[5] = { 0x46546C67, 2, uint32(12 + 8 + Text.Size() + 8 + Binary.Size()), uint32(Text.Size()), 0x4E4F534A };
    const uint32 BinaryHeader[2] = { uint32(Binary.Size()), 0x004E4942 };

    TArray<uint8> Glb;
    Glb.Append(reinterpret_cast<const uint8*>(Header), sizeof(Header));
    Glb.Append(Text);
    Glb.Append(reinterpret_cast<const uint8*>(BinaryHeader), sizeof(BinaryHeader));
    Glb.Append(Binary);
    return Glb;
}

// A Khronos glTF-Sample-Assets model under DXR_GLTF_SAMPLES, laid out as the repository's Models/<Name>/<Variant>/<Name>.gltf or as <Name>/<Variant>/<Name>.gltf
static FString FindKhronosSample(const FString& Samples, const CHAR_T* Name, const CHAR_T* Variant)
{
    for (const FString& Folder : { Samples + TEXT("/Models/"), Samples + TEXT("/") })
    {
        const FString Path = FString::Printf(TEXT("%s%s/%s/%s.gltf"), *Folder, Name, Variant, Name);
        if (FPlatformFile::IsFile(*Path))
        {
            return Path;
        }
    }

    return FString();
}

// A quaternion's turn of a vector, v + 2w(u x v) + u x 2(u x v)
static FVector3 RotateByQuaternion(const FVector4& Quaternion, const FVector3& Vector)
{
    const FVector3 Axis(Quaternion.X, Quaternion.Y, Quaternion.Z);
    const FVector3 Twice = Axis.CrossProduct(Vector) * 2.0f;
    return Vector + Twice * Quaternion.W + Axis.CrossProduct(Twice);
}

static bool IsNear(float Value, float Expected)
{
    return Math::Abs(Value - Expected) < 1.0e-4f;
}

bool GLTFImporter_Test()
{
    TEST_BEGIN();

    const FString Root = File::MakeAbsolute(TEXT("GLTFImporterTests.Scratch"));
    File::DeleteDirectoryTree(Root);

    FGLTFImporter Importer;

    TEST_SECTION(TEXT("A .gltf with an external buffer and image imports its hierarchy, shared mesh, material and texture, mirrored left-handed"));
    {
        TArray<uint8> Buffer;
        AppendFloats(Buffer, { 0, 0, 1,  1, 0, 1,  0, 1, 1 });                    // POSITION @0
        AppendFloats(Buffer, { 0, 0, 1,  0, 0, 1,  0, 0, 1 });                    // NORMAL @36
        AppendFloats(Buffer, { 1, 0, 0, 1,  1, 0, 0, 1,  1, 0, 0, 1 });           // TANGENT @72
        AppendFloats(Buffer, { 0, 0,  1, 0,  0, 1 });                             // TEXCOORD_0 @120
        AppendShorts(Buffer, { 0, 1, 2 });                                        // indices @144
        PadTo4(Buffer, 0);

        TEST_EXPECT(WriteBytes(Root + TEXT("/Plant/plant.bin"), Buffer));
        TEST_EXPECT(WritePng(Root + TEXT("/Plant/leaf mask.png")));
        TEST_EXPECT(WriteText(Root + TEXT("/Plant/plant.gltf"), FString(TEXT(R"({
            "asset": { "version": "2.0" },
            "scene": 0,
            "scenes": [ { "nodes": [ 0 ] } ],
            "nodes": [
                { "name": "Root", "translation": [ 1, 2, 3 ], "mesh": 0, "children": [ 1 ] },
                { "name": "Child", "matrix": [ 2, 0, 0, 0,  0, 2, 0, 0,  0, 0, 2, 0,  0, 0, 0, 1 ], "mesh": 0 }
            ],
            "meshes": [ { "name": "Leaf", "primitives": [ { "attributes": { "POSITION": 0, "NORMAL": 1, "TANGENT": 2, "TEXCOORD_0": 3 }, "indices": 4, "material": 0 } ] } ],
            "materials": [ {
                "name": "Leaves",
                "pbrMetallicRoughness": { "baseColorFactor": [ 1, 1, 1, 0.8 ], "baseColorTexture": { "index": 0 }, "metallicRoughnessTexture": { "index": 0 } },
                "alphaMode": "MASK", "alphaCutoff": 0.25, "doubleSided": true
            } ],
            "textures": [ { "source": 0 } ],
            "images": [ { "uri": "leaf%20mask.png" } ],
            "buffers": [ { "uri": "plant.bin", "byteLength": 152 } ],
            "bufferViews": [
                { "buffer": 0, "byteOffset": 0, "byteLength": 36 },
                { "buffer": 0, "byteOffset": 36, "byteLength": 36 },
                { "buffer": 0, "byteOffset": 72, "byteLength": 48 },
                { "buffer": 0, "byteOffset": 120, "byteLength": 24 },
                { "buffer": 0, "byteOffset": 144, "byteLength": 6 }
            ],
            "accessors": [
                { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 1 ], "max": [ 1, 1, 1 ] },
                { "bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3" },
                { "bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC4" },
                { "bufferView": 3, "componentType": 5126, "count": 3, "type": "VEC2" },
                { "bufferView": 4, "componentType": 5123, "count": 3, "type": "SCALAR" }
            ]
        })"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Plant/plant.gltf")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Error.IsEmpty());

        TEST_EXPECT(Scene.Nodes.Size() == 2 && Scene.Meshes.Size() == 1 && Scene.Materials.Size() == 1 && Scene.Textures.Size() == 1);
        TEST_EXPECT(Scene.Nodes[0].Name.Equals(TEXT("Root")) && Scene.Nodes[1].Parent == 0 && Scene.Nodes[0].Mesh == 0 && Scene.Nodes[1].Mesh == 0);
        TEST_EXPECT(Scene.Nodes[1].Materials.Size() == 1 && Scene.Nodes[1].Materials[0] == 0);

        const FVector3 Translation = Scene.Nodes[0].LocalTransform.GetTranslation();
        TEST_EXPECT(IsNear(Translation.X, 1.0f) && IsNear(Translation.Y, 2.0f) && IsNear(Translation.Z, -3.0f));

        const FMeshData& Mesh = Scene.Meshes[0];
        TEST_EXPECT(Mesh.Name.Equals(TEXT("Leaf")) && Mesh.Vertices.Size() == 3 && Mesh.Indices.Size() == 3 && Mesh.SubMeshes.Size() == 1);
        TEST_EXPECT(Mesh.Indices[0] == 0 && Mesh.Indices[1] == 2 && Mesh.Indices[2] == 1);
        TEST_EXPECT(IsNear(Mesh.Vertices[1].Position.X, 1.0f) && IsNear(Mesh.Vertices[1].Position.Z, -1.0f));
        TEST_EXPECT(IsNear(Mesh.Vertices[0].Normal.Z, -1.0f));
        TEST_EXPECT(IsNear(Mesh.Vertices[2].TexCoord.Y, 1.0f));

        // w = 1 has the bitangent up the image, the engine's sign for down it is -1, and mirroring the mesh flips it again
        TEST_EXPECT(IsNear(Mesh.Vertices[0].TangentSign, 1.0f));

        const FImportMaterial& Material = Scene.Materials[0];
        TEST_EXPECT(Material.Name.Equals(TEXT("Leaves")) && IsNear(Material.Opacity, 0.8f * 0.5f / 0.25f) && !Material.bAlphaBlend);
        TEST_EXPECT(IsEnumFlagSet(Material.MaterialFlags, EMaterialFlags::EnableAlpha) && IsEnumFlagSet(Material.MaterialFlags, EMaterialFlags::DoubleSided));
        TEST_EXPECT(IsEnumFlagSet(Material.MaterialFlags, EMaterialFlags::NormalMapPositiveY));
        TEST_EXPECT(Material.Textures[EMaterialTexture::Diffuse] == 0 && Material.Textures[EMaterialTexture::Roughness] == 0);
        TEST_EXPECT(Material.Routes[EMaterialScalar::Roughness].Texture == EMaterialTexture::Roughness && Material.Routes[EMaterialScalar::Roughness].Channel == ETextureChannel::G);
        TEST_EXPECT(Material.Routes[EMaterialScalar::Metallic].Channel == ETextureChannel::B);

        TEST_EXPECT(Scene.Textures[0].SourcePath.Equals(Root + TEXT("/Plant/leaf mask.png")) && Scene.Textures[0].EmbeddedData.IsEmpty());
        TEST_EXPECT(Scene.CompanionFiles.Size() == 1 && Scene.CompanionFiles[0].Equals(Root + TEXT("/Plant/plant.bin")));
    }

    TEST_SECTION(TEXT("Strips, fans, primitives without indices or normals, sparse accessors and quantized coordinates become flat-shaded triangles"));
    {
        TArray<uint8> Buffer;
        AppendFloats(Buffer, { 0, 0, 0,  1, 0, 0,  0, 1, 0,  1, 1, 0 });          // POSITION @0, 48 bytes
        AppendShorts(Buffer, { 0, 0,  65535, 0,  0, 65535,  65535, 65535 });     // TEXCOORD_0 as normalized shorts @48, 16 bytes
        AppendShorts(Buffer, { 3, 0 });                                           // sparse indices @64
        AppendFloats(Buffer, { 5, 5, 0 });                                        // sparse values @68, 12 bytes

        TEST_EXPECT(WriteBytes(Root + TEXT("/Strips/strips.bin"), Buffer));
        TEST_EXPECT(WriteText(Root + TEXT("/Strips/strips.gltf"), FString(TEXT(R"({
            "asset": { "version": "2.0" },
            "extensionsUsed": [ "KHR_mesh_quantization" ],
            "extensionsRequired": [ "KHR_mesh_quantization" ],
            "nodes": [ { "mesh": 0 } ],
            "meshes": [ { "primitives": [
                { "attributes": { "POSITION": 0 }, "mode": 5 },
                { "attributes": { "POSITION": 1, "TEXCOORD_0": 2 }, "mode": 6 }
            ] } ],
            "buffers": [ { "uri": "strips.bin", "byteLength": 80 } ],
            "bufferViews": [
                { "buffer": 0, "byteOffset": 0, "byteLength": 48 },
                { "buffer": 0, "byteOffset": 48, "byteLength": 16 },
                { "buffer": 0, "byteOffset": 64, "byteLength": 2 },
                { "buffer": 0, "byteOffset": 68, "byteLength": 12 }
            ],
            "accessors": [
                { "bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
                { "bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 5, 5, 0 ],
                  "sparse": { "count": 1, "indices": { "bufferView": 2, "componentType": 5123 }, "values": { "bufferView": 3 } } },
                { "bufferView": 1, "componentType": 5123, "normalized": true, "count": 4, "type": "VEC2" }
            ]
        })"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Strips/strips.gltf")), EMeshImportFlags::Default, Scene, Error));

        TEST_EXPECT(Scene.Nodes.Size() == 1 && Scene.Nodes[0].Name.Equals(TEXT("Node0")) && Scene.Meshes.Size() == 1);
        TEST_EXPECT(Scene.Nodes[0].Materials.Size() == 2 && Scene.Nodes[0].Materials[0] == -1 && Scene.Nodes[0].Materials[1] == -1);

        const FMeshData& Mesh = Scene.Meshes[0];
        TEST_EXPECT(Mesh.SubMeshes.Size() == 2 && Mesh.SubMeshes[0].IndexCount == 6 && Mesh.SubMeshes[0].VertexCount == 6 && Mesh.SubMeshes[1].IndexCount == 6);
        TEST_EXPECT(Mesh.SubMeshes[1].MaterialIndex == 1 && Mesh.SubMeshes[1].BaseVertex == 6);

        // The first strip triangle is (0, 1, 2), facing +Z before the mesh is mirrored
        TEST_EXPECT(IsNear(Mesh.Vertices[0].Normal.Z, -1.0f));

        bool bFoundSparse  = false;
        bool bFoundOneUV   = false;
        for (uint32 Vertex = Mesh.SubMeshes[1].BaseVertex; Vertex < Mesh.SubMeshes[1].BaseVertex + Mesh.SubMeshes[1].VertexCount; ++Vertex)
        {
            bFoundSparse = bFoundSparse || IsNear(Mesh.Vertices[Vertex].Position.X, 5.0f);
            bFoundOneUV  = bFoundOneUV || (IsNear(Mesh.Vertices[Vertex].TexCoord.X, 1.0f) && IsNear(Mesh.Vertices[Vertex].TexCoord.Y, 1.0f));
        }

        TEST_EXPECT(bFoundSparse && bFoundOneUV);
    }

    TEST_SECTION(TEXT("A file requiring an extension the importer doesn't support fails, naming it"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Draco/draco.gltf"), FString(TEXT(R"({
            "asset": { "version": "2.0" },
            "extensionsUsed": [ "KHR_draco_mesh_compression" ],
            "extensionsRequired": [ "KHR_draco_mesh_compression" ]
        })"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(!Importer.ImportFromFile(FStringView(Root + TEXT("/Draco/draco.gltf")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Error.Contains(TEXT("KHR_draco_mesh_compression")) && Error.Contains(TEXT("compressed geometry")));

        TEST_EXPECT(WriteText(Root + TEXT("/Unknown/unknown.gltf"), FString(TEXT(R"({ "asset": { "version": "2.0" }, "extensionsRequired": [ "EXT_made_up" ] })"))));
        TEST_EXPECT(!Importer.ImportFromFile(FStringView(Root + TEXT("/Unknown/unknown.gltf")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Error.Contains(TEXT("EXT_made_up")));

        TEST_EXPECT(!Importer.ImportFromFile(FStringView(Root + TEXT("/Missing/missing.gltf")), EMeshImportFlags::Default, Scene, Error) && Error.Contains(TEXT("missing.gltf")));
    }

    TEST_SECTION(TEXT("A file requiring KHR_materials_unlit imports, its unlit material lit with a warning"));
    {
        TArray<uint8> Buffer;
        AppendFloats(Buffer, { 0, 0, 0,  1, 0, 0,  0, 1, 0 });
        TEST_EXPECT(WriteBytes(Root + TEXT("/Unlit/unlit.bin"), Buffer));
        TEST_EXPECT(WriteText(Root + TEXT("/Unlit/unlit.gltf"), FString(TEXT(R"({
            "asset": { "version": "2.0" },
            "extensionsUsed": [ "KHR_materials_unlit" ],
            "extensionsRequired": [ "KHR_materials_unlit" ],
            "nodes": [ { "mesh": 0 } ],
            "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 }, "material": 0 } ] } ],
            "materials": [ { "name": "Flat", "pbrMetallicRoughness": { "baseColorFactor": [ 1, 0.5, 0.25, 1 ] }, "extensions": { "KHR_materials_unlit": {} } } ],
            "buffers": [ { "uri": "unlit.bin", "byteLength": 36 } ],
            "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 36 } ],
            "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] } ]
        })"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Unlit/unlit.gltf")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Scene.Meshes.Size() == 1 && Scene.Materials.Size() == 1 && IsNear(Scene.Materials[0].Diffuse.Y, 0.5f));

        bool bWarned = false;
        for (const FString& Warning : Scene.Warnings)
        {
            bWarned = bWarned || (Warning.Contains(TEXT("Flat")) && Warning.Contains(TEXT("unlit")));
        }

        TEST_EXPECT(bWarned);
    }

    TEST_SECTION(TEXT("A mesh of points or lines alone is left out with a warning, and its node kept for its children"));
    {
        TArray<uint8> Buffer;
        AppendFloats(Buffer, { 0, 0, 0,  1, 0, 0,  0, 1, 0 });
        TEST_EXPECT(WriteBytes(Root + TEXT("/Points/points.bin"), Buffer));
        TEST_EXPECT(WriteText(Root + TEXT("/Points/points.gltf"), FString(TEXT(R"({
            "asset": { "version": "2.0" },
            "scenes": [ { "nodes": [ 0 ] } ],
            "nodes": [ { "name": "Cloud", "mesh": 0, "children": [ 1 ] }, { "name": "Face", "mesh": 1 } ],
            "meshes": [
                { "name": "Dots", "primitives": [ { "attributes": { "POSITION": 0 }, "mode": 0 }, { "attributes": { "POSITION": 0 }, "mode": 1 } ] },
                { "name": "Triangle", "primitives": [ { "attributes": { "POSITION": 0 } } ] }
            ],
            "buffers": [ { "uri": "points.bin", "byteLength": 36 } ],
            "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 36 } ],
            "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] } ]
        })"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Points/points.gltf")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Scene.Meshes.Size() == 1 && Scene.Meshes[0].Name.Equals(TEXT("Triangle")) && Scene.Nodes.Size() == 2);
        if (Scene.Meshes.Size() == 1 && Scene.Nodes.Size() == 2)
        {
            TEST_EXPECT(Scene.Nodes[0].Name.Equals(TEXT("Cloud")) && Scene.Nodes[0].Mesh == -1 && Scene.Nodes[0].Materials.IsEmpty());
            TEST_EXPECT(Scene.Nodes[1].Name.Equals(TEXT("Face")) && Scene.Nodes[1].Parent == 0 && Scene.Nodes[1].Mesh == 0);
        }

        bool bWarned = false;
        for (const FString& Warning : Scene.Warnings)
        {
            bWarned = bWarned || (Warning.Contains(TEXT("Dots")) && Warning.Contains(TEXT("points or lines")));
        }

        TEST_EXPECT(bWarned);
    }

    // A quad in a GLB, with an embedded image, a texture transform, a blended material, a spot light and a camera
    TArray<uint8> Png;
    TEST_EXPECT(WritePng(Root + TEXT("/Lamp/source.png")) && ReadBytes(Root + TEXT("/Lamp/source.png"), Png));

    TArray<uint8> Binary;
    AppendFloats(Binary, { 0, 0, 0,  1, 0, 0,  0, 1, 0 });                        // POSITION @0
    AppendFloats(Binary, { 0, 0, 1,  0, 0, 1,  0, 0, 1 });                        // NORMAL @36
    AppendFloats(Binary, { 0, 0,  1, 0,  0, 1 });                                 // TEXCOORD_0 @72
    const int32 ImageOffset = Binary.Size();                                      // @96
    Binary.Append(Png);

    const FString LampJson = FString::Printf(TEXT(R"({
        "asset": { "version": "2.0" },
        "extensionsUsed": [ "KHR_texture_transform", "KHR_lights_punctual" ],
        "extensionsRequired": [ "KHR_texture_transform" ],
        "extensions": { "KHR_lights_punctual": { "lights": [ { "name": "Bulb", "type": "spot", "color": [ 1, 0.5, 0 ], "intensity": 20, "range": 10,
            "spot": { "innerConeAngle": 0.1, "outerConeAngle": 0.5 } } ] } },
        "nodes": [
            { "name": "Shade", "mesh": 0, "children": [ 1, 2 ] },
            { "name": "BulbNode", "extensions": { "KHR_lights_punctual": { "light": 0 } } },
            { "name": "View", "camera": 0 }
        ],
        "cameras": [ { "type": "perspective", "perspective": { "yfov": 0.8, "znear": 0.1, "aspectRatio": 1.5 } } ],
        "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2 }, "material": 0 } ] } ],
        "materials": [ { "name": "Glass", "alphaMode": "BLEND", "pbrMetallicRoughness": { "baseColorFactor": [ 1, 1, 1, 0.5 ],
            "baseColorTexture": { "index": 0, "extensions": { "KHR_texture_transform": { "offset": [ 0.5, 0 ], "scale": [ 2, 2 ] } } } } } ],
        "textures": [ { "source": 0 } ],
        "images": [ { "name": "shade", "bufferView": 3, "mimeType": "image/png" } ],
        "buffers": [ { "byteLength": %d } ],
        "bufferViews": [
            { "buffer": 0, "byteOffset": 0, "byteLength": 36 },
            { "buffer": 0, "byteOffset": 36, "byteLength": 36 },
            { "buffer": 0, "byteOffset": 72, "byteLength": 24 },
            { "buffer": 0, "byteOffset": %d, "byteLength": %d }
        ],
        "accessors": [
            { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
            { "bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3" },
            { "bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2" }
        ]
    })"), Binary.Size() + (4 - Binary.Size() % 4) % 4, ImageOffset, Png.Size());

    TEST_EXPECT(WriteBytes(Root + TEXT("/Lamp/lamp.glb"), MakeGlb(LampJson, Binary)));

    TEST_SECTION(TEXT("A GLB's embedded image, texture transform, blended material, light and camera are imported"));
    {
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Lamp/lamp.glb")), EMeshImportFlags::Default, Scene, Error));
        TEST_EXPECT(Error.IsEmpty());

        TEST_EXPECT(Scene.Textures.Size() == 1 && Scene.Textures[0].EmbeddedData.Size() == Png.Size() && Scene.Textures[0].SourcePath.Equals(Root + TEXT("/Lamp/shade.png")));
        TEST_EXPECT(Scene.CompanionFiles.IsEmpty());

        // u' = 0.5 + 2u, v' = 2v
        const FMeshData& Mesh = Scene.Meshes[0];
        TEST_EXPECT(IsNear(Mesh.Vertices[1].TexCoord.X, 2.5f) && IsNear(Mesh.Vertices[2].TexCoord.Y, 2.0f) && IsNear(Mesh.Vertices[0].TexCoord.X, 0.5f));

        TEST_EXPECT(Scene.Materials[0].bAlphaBlend && IsNear(Scene.Materials[0].Opacity, 0.5f) && !IsEnumFlagSet(Scene.Materials[0].MaterialFlags, EMaterialFlags::EnableAlpha));

        TEST_EXPECT(Scene.Lights.Size() == 1 && Scene.Lights[0].Type == EImportLightType::Spot && Scene.Lights[0].Name.Equals(TEXT("Bulb")));
        TEST_EXPECT(IsNear(Scene.Lights[0].Intensity, 20.0f) && IsNear(Scene.Lights[0].Range, 10.0f) && IsNear(Scene.Lights[0].Color.Y, 0.5f));
        TEST_EXPECT(IsNear(Scene.Lights[0].InnerConeAngle, 0.1f) && IsNear(Scene.Lights[0].OuterConeAngle, 0.5f));

        TEST_EXPECT(Scene.Cameras.Size() == 1 && !Scene.Cameras[0].bOrthographic && IsNear(Scene.Cameras[0].VerticalFov, 0.8f));
        TEST_EXPECT(IsNear(Scene.Cameras[0].AspectRatio, 1.5f) && IsNear(Scene.Cameras[0].NearPlane, 0.1f) && Scene.Cameras[0].FarPlane == 0.0f);

        TEST_EXPECT(Scene.Nodes.Size() == 3 && Scene.Nodes[1].Light == 0 && Scene.Nodes[1].Parent == 0 && Scene.Nodes[2].Camera == 0 && Scene.Nodes[0].Light == -1);
    }

    TEST_SECTION(TEXT("Imported as assets, the embedded image is a texture and the blended material is alpha-tested, or opaque with a warning"));
    {
        const FString Content = Root + TEXT("/Game/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        TSharedPtr<FModelAssetFactory>   ModelFactory   = MakeSharedPtr<FModelAssetFactory>(TextureFactory);

        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(ModelFactory);

        const FAssetImportResult Result = AssetImporter.ImportFile(Root + TEXT("/Lamp/lamp.glb"), TEXT("/Project/Lamp"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Lamp/Textures/shade.dxrasset"))));
        TEST_EXPECT(Result.WrittenAssets.Contains(FString(TEXT("/Project/Lamp/Materials/Glass.dxrmaterial"))));

        FMaterialAssetData Glass;
        FString            Error;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Lamp/Materials/Glass.dxrmaterial"), Glass, Error));
        // Its factor of 0.5 blends it under the Auto blend mode, whatever its texture's alpha
        TEST_EXPECT(IsEnumFlagSet(Glass.Info.MaterialFlags, EMaterialFlags::Translucent) && !IsEnumFlagSet(Glass.Info.MaterialFlags, EMaterialFlags::EnableAlpha) && IsNear(Glass.Info.Opacity, 0.5f));
        TEST_EXPECT(Glass.Info.Routes[EMaterialScalar::Opacity].Slot == EMaterialTextureSlot::BaseColor && Glass.Info.Routes[EMaterialScalar::Opacity].Channel == ETextureChannel::A);

        // Its light and camera have nowhere to go yet, which the import says
        const TArray<FString> Warnings = GetWarningsBesidesCompression(Result.Warnings);
        TEST_EXPECT(Warnings.Size() == 1 && Warnings[0].Contains(TEXT("place 1 lights and 1 cameras, which a model import doesn't keep")));

        // BlendAsMask, kept from before, and the Mask blend mode alpha-test it at the cutoff instead
        for (const CHAR_T* Setting : { TEXT("BlendAsMask"), TEXT("BlendMode") })
        {
            FAssetImportOptions Options;
            Options.Settings = FJsonValue::MakeObject();
            Options.Settings.AddMember(Setting, FString(Setting) == TEXT("BlendAsMask") ? FJsonValue(true) : FJsonValue(TEXT("Mask")));

            const FString            Folder = FString(TEXT("/Project/Lamp")) + Setting;
            const FAssetImportResult Masked = AssetImporter.ImportFile(Root + TEXT("/Lamp/lamp.glb"), Folder, Options);
            TEST_EXPECT(Masked.Error == EAssetImportError::None);
            TEST_EXPECT(MaterialAssets::LoadFromFile(Content + FString(TEXT("/Lamp")) + Setting + TEXT("/Materials/Glass.dxrmaterial"), Glass, Error));
            TEST_EXPECT(IsEnumFlagSet(Glass.Info.MaterialFlags, EMaterialFlags::EnableAlpha) && !IsEnumFlagSet(Glass.Info.MaterialFlags, EMaterialFlags::Translucent) && IsNear(Glass.Info.Opacity, 0.5f));
        }

        // The leaf's MASK at 0.25 under a base alpha of 0.8 tests its texture at 0.25 / 0.8, which the texture is built for: its mips and hidden
        // colour are a standalone build's at that cutoff, not one's without (3.22e)
        TEST_EXPECT(AssetImporter.ImportFile(Root + TEXT("/Plant/plant.gltf"), TEXT("/Project/Plant")).Error == EAssetImportError::None);
        FTextureAssetData Imported;
        FTextureAssetData Tested;
        FTextureAssetData Plain;
        FJsonValue        Settings = FJsonValue::MakeObject();
        Settings.AddMember(TEXT("Usage"), FJsonValue(TEXT("Color")));
        TEST_EXPECT(ReadTextureData(Content + TEXT("/Plant/Textures/leaf mask.dxrasset"), Imported) && BuildTextureData(Root + TEXT("/Plant/leaf mask.png"), Settings, Plain));

        // The import read the buffer and the texture besides the file, which its assets record
        FAssetMetadata PlantMetadata;
        TEST_EXPECT(AssetMetadata::ReadFromFile(Content + TEXT("/Plant/Textures/leaf mask.dxrasset"), PlantMetadata, Error) && PlantMetadata.CompanionFiles.Size() == 2);
        TEST_EXPECT(PlantMetadata.CompanionFiles.Size() == 2 && PlantMetadata.CompanionFiles[0].File.EndsWith(TEXT("/Plant/plant.bin")) && PlantMetadata.CompanionFiles[1].File.EndsWith(TEXT("/Plant/leaf mask.png")));
        Settings.AddMember(TEXT("AlphaCutoff"), FJsonValue(0.25f / 0.8f));
        TEST_EXPECT(BuildTextureData(Root + TEXT("/Plant/leaf mask.png"), Settings, Tested));
        TEST_EXPECT(HaveSameMips(Imported, Tested) && !HaveSameMips(Imported, Plain));

        // Shared with an opaque material, which shows the texels the test would hide, the texture is built as it is
        FString Shared;
        TEST_EXPECT(ReadText(Root + TEXT("/Plant/plant.gltf"), Shared));
        TEST_EXPECT(ReplaceFirst(Shared, TEXT(R"("primitives": [ { "attributes": { "POSITION": 0, "NORMAL": 1, "TANGENT": 2, "TEXCOORD_0": 3 }, "indices": 4, "material": 0 } ])"),
            TEXT(R"("primitives": [ { "attributes": { "POSITION": 0, "NORMAL": 1, "TANGENT": 2, "TEXCOORD_0": 3 }, "indices": 4, "material": 0 }, { "attributes": { "POSITION": 0, "NORMAL": 1, "TANGENT": 2, "TEXCOORD_0": 3 }, "indices": 4, "material": 1 } ])")));
        TEST_EXPECT(ReplaceFirst(Shared, TEXT(R"("alphaMode": "MASK", "alphaCutoff": 0.25, "doubleSided": true
            } ],)"), TEXT(R"("alphaMode": "MASK", "alphaCutoff": 0.25, "doubleSided": true
            }, { "name": "Bark", "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } } ],)")));
        TEST_EXPECT(WriteText(Root + TEXT("/Plant/shared.gltf"), Shared));
        TEST_EXPECT(AssetImporter.ImportFile(Root + TEXT("/Plant/shared.gltf"), TEXT("/Project/Shared")).Error == EAssetImportError::None);
        TEST_EXPECT(ReadTextureData(Content + TEXT("/Shared/Textures/leaf mask.dxrasset"), Imported) && HaveSameMips(Imported, Plain));

        TArray<FString> Companions;
        ModelFactory->GetCompanionFiles(Root + TEXT("/Plant/plant.gltf"), Companions);
        TEST_EXPECT(Companions.Contains(Root + TEXT("/Plant/plant.bin")) && Companions.Contains(Root + TEXT("/Plant/leaf mask.png")));
    }

    TEST_SECTION(TEXT("A node's rotation and scale compose as glTF has them, a strip's triangles alternate their winding, and a material's texture coordinate set is read"));
    {
        TArray<uint8> Buffer;
        AppendFloats(Buffer, { 0, 0, 0,  1, 0, 0,  0, 1, 0,  1, 1, 0 });
        AppendFloats(Buffer, { 0, 0,  0, 0,  0, 0,  0, 0 });
        AppendFloats(Buffer, { 0.1f, 0.2f,  0.3f, 0.4f,  0.5f, 0.6f,  0.7f, 0.8f });
        TEST_EXPECT(WriteBytes(Root + TEXT("/Strip/strip.bin"), Buffer));
        TEST_EXPECT(WriteText(Root + TEXT("/Strip/strip.gltf"), FString(TEXT(R"({
            "asset": { "version": "2.0" },
            "scenes": [ { "nodes": [ 0 ] } ],
            "nodes": [ { "name": "Turned", "mesh": 0, "translation": [ 1, 2, 3 ], "rotation": [ 0, 0, 0.70710678, 0.70710678 ], "scale": [ 2, 2, 2 ] } ],
            "meshes": [ { "name": "Strip", "primitives": [ { "attributes": { "POSITION": 0, "TEXCOORD_0": 1, "TEXCOORD_1": 2 }, "mode": 5, "material": 0 } ] } ],
            "materials": [ { "pbrMetallicRoughness": { "baseColorTexture": { "index": 0, "texCoord": 1 } } } ],
            "textures": [ { "source": 0 } ],
            "images": [ { "uri": "tex.png" } ],
            "buffers": [ { "uri": "strip.bin", "byteLength": 112 } ],
            "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 48 }, { "buffer": 0, "byteOffset": 48, "byteLength": 32 }, { "buffer": 0, "byteOffset": 80, "byteLength": 32 } ],
            "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
                           { "bufferView": 1, "componentType": 5126, "count": 4, "type": "VEC2" }, { "bufferView": 2, "componentType": 5126, "count": 4, "type": "VEC2" } ]
        })"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Strip/strip.gltf")), EMeshImportFlags::None, Scene, Error) && Scene.Meshes.Size() == 1 && Scene.Nodes.Size() == 1);
        if (Scene.Meshes.Size() == 1 && Scene.Nodes.Size() == 1)
        {
            // Flat, each triangle has its own corners: the strip's second is 1, 3, 2, and the first corner reads its second coordinates
            const TArray<FSourceVertex>& Vertices = Scene.Meshes[0].Vertices;
            TEST_EXPECT(Vertices.Size() == 6 && Vertices[3].Position == FVector3(1.0f, 0.0f, 0.0f) && Vertices[4].Position == FVector3(1.0f, 1.0f, 0.0f) && Vertices[5].Position == FVector3(0.0f, 1.0f, 0.0f));
            TEST_EXPECT(Vertices.Size() == 6 && Math::Abs(Vertices[0].TexCoord.X - 0.1f) < 1.0e-6f && Math::Abs(Vertices[0].TexCoord.Y - 0.2f) < 1.0e-6f);

            // Turned a quarter about Z, doubled and moved, (1, 0, 0) stands at (1, 4, 3)
            const FVector3 Placed = ImportScenes::GetWorldTransform(Scene, 0).TransformCoord(FVector3(1.0f, 0.0f, 0.0f));
            TEST_EXPECT((Placed - FVector3(1.0f, 4.0f, 3.0f)).GetLength() < 1.0e-5f);
        }
    }

    TEST_SECTION(TEXT("Blender's EXT and KHR meshopt exports import as its uncompressed export does, the same triangles and coordinates, positions and normals within the filter's precision"));
    {
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/GLTF/");
        FImportScene  Plain;
        FString       Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + TEXT("meshopt_plain.glb")), EMeshImportFlags::None, Plain, Error) && Plain.Meshes.Size() == 2);
        for (const CHAR_T* Name : { TEXT("meshopt_ext.glb"), TEXT("meshopt_khr.glb") })
        {
            FImportScene Compressed;
            TEST_EXPECT(Importer.ImportFromFile(FStringView(Fixtures + Name), EMeshImportFlags::None, Compressed, Error) && Compressed.Meshes.Size() == Plain.Meshes.Size());
            bool bWarned = false;
            for (const FString& Warning : Compressed.Warnings)
            {
                bWarned = bWarned || Warning.Contains(TEXT("quaternions a stride of 16"));
            }

            TEST_EXPECT(bWarned);
            for (int32 Mesh = 0; Mesh < Compressed.Meshes.Size() && Mesh < Plain.Meshes.Size(); ++Mesh)
            {
                const FMeshData& A = Plain.Meshes[Mesh];
                const FMeshData& B = Compressed.Meshes[Mesh];
                // meshopt's triangle codec may start a triangle at another corner, keeping its winding, so each is compared in any rotation
                const auto IsSame = [](const FSourceVertex& P, const FSourceVertex& Q)
                {
                    return (P.Position - Q.Position).GetLength() < 1.0e-2f && (P.Normal - Q.Normal).GetLength() < 1.0e-2f && P.TexCoord == Q.TexCoord;
                };

                bool  bMatches = A.Indices.Size() == B.Indices.Size() && A.Vertices.Size() == B.Vertices.Size();
                int32 Triangle = 0;
                for (; bMatches && Triangle < A.Indices.Size() / 3; ++Triangle)
                {
                    bool bRotated = false;
                    for (int32 Rotation = 0; Rotation < 3 && !bRotated; ++Rotation)
                    {
                        bRotated = true;
                        for (int32 Corner = 0; Corner < 3; ++Corner)
                        {
                            bRotated = bRotated && IsSame(A.Vertices[A.Indices[Triangle * 3 + Corner]], B.Vertices[B.Indices[Triangle * 3 + (Corner + Rotation) % 3]]);
                        }
                    }

                    bMatches = bRotated;
                }

                TEST_EXPECT(bMatches);
                if (!bMatches)
                {
                    LOG_ERROR("[GLTFImporterTests]: %s's mesh '%s' differs at triangle %d", Name, *B.Name, Triangle - 1);
                }
            }
        }
    }

    TEST_SECTION(TEXT("Normal scale, occlusion strength, volume and a sampler's filter are kept; a texture on a second set of coordinates and extensions not imported are warned of; GPU instances become an instancer"));
    {
        TArray<uint8> Buffer;
        AppendFloats(Buffer, { 0, 0, 0,  1, 0, 0,  0, 1, 0 });
        AppendFloats(Buffer, { 0, 0,  1, 0,  0, 1 });
        AppendFloats(Buffer, { 0.5f, 0.5f,  0.75f, 0.5f,  0.5f, 0.75f });
        AppendFloats(Buffer, { 1, 2, 3,  4, 5, 6 });
        AppendFloats(Buffer, { 0, 0, 0, 1,  0.5f, 0.5f, 0.5f, 0.5f });
        AppendFloats(Buffer, { 1, 1, 1,  2, 2, 2 });
        TEST_EXPECT(WriteBytes(Root + TEXT("/Layered/layered.bin"), Buffer));
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/layered.gltf"), FString(TEXT(R"({
            "asset": { "version": "2.0" },
            "extensionsUsed": [ "EXT_mesh_gpu_instancing", "KHR_materials_volume", "KHR_materials_transmission", "KHR_materials_clearcoat", "VENDOR_thing" ],
            "scenes": [ { "nodes": [ 0, 1 ] } ],
            "nodes": [ { "name": "Plain", "mesh": 0 },
                       { "name": "Crowd", "mesh": 0, "translation": [ 10, 0, 0 ], "extensions": { "EXT_mesh_gpu_instancing": { "attributes": { "TRANSLATION": 3, "ROTATION": 4, "SCALE": 5 } } } } ],
            "meshes": [ { "name": "Tri", "primitives": [ { "attributes": { "POSITION": 0, "TEXCOORD_0": 1, "TEXCOORD_1": 2 }, "material": 0 } ] } ],
            "materials": [ { "name": "Layered", "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } }, "normalTexture": { "index": 0, "scale": 0.5 },
                             "occlusionTexture": { "index": 0, "texCoord": 1, "strength": 0.25 },
                             "extensions": { "KHR_materials_volume": { "thicknessFactor": 0.5, "attenuationDistance": 2, "attenuationColor": [ 0.5, 0.25, 1 ], "thicknessTexture": { "index": 0 } },
                                             "KHR_materials_transmission": { "transmissionFactor": 1, "transmissionTexture": { "index": 0, "texCoord": 1 } },
                                             "KHR_materials_clearcoat": { "clearcoatFactor": 1 } } } ],
            "textures": [ { "source": 0, "sampler": 0 } ],
            "images": [ { "uri": "tex.png" } ],
            "samplers": [ { "magFilter": 9728 } ],
            "buffers": [ { "uri": "layered.bin", "byteLength": 164 } ],
            "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 36 }, { "buffer": 0, "byteOffset": 36, "byteLength": 24 }, { "buffer": 0, "byteOffset": 60, "byteLength": 24 },
                             { "buffer": 0, "byteOffset": 84, "byteLength": 24 }, { "buffer": 0, "byteOffset": 108, "byteLength": 32 }, { "buffer": 0, "byteOffset": 140, "byteLength": 24 } ],
            "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
                           { "bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC2" }, { "bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2" },
                           { "bufferView": 3, "componentType": 5126, "count": 2, "type": "VEC3" }, { "bufferView": 4, "componentType": 5126, "count": 2, "type": "VEC4" },
                           { "bufferView": 5, "componentType": 5126, "count": 2, "type": "VEC3" } ]
        })"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Layered/layered.gltf")), EMeshImportFlags::None, Scene, Error) && Scene.Materials.Size() == 1);
        if (Scene.Materials.Size() == 1)
        {
            const FImportMaterial& Layered = Scene.Materials[0];
            TEST_EXPECT(Layered.NormalScale == 0.5f && Layered.OcclusionStrength == 0.25f && Layered.Textures[EMaterialTexture::Normal] >= 0 && Layered.Textures[EMaterialTexture::AmbientOcclusion] < 0);
            TEST_EXPECT(!Layered.Routes[EMaterialScalar::Occlusion].IsRouted() && Layered.Filter == EMaterialTextureFilter::Nearest);
            TEST_EXPECT(Layered.Thickness == 0.5f && Layered.AttenuationDistance == 2.0f && Layered.AttenuationColor == FVector3(0.5f, 0.25f, 1.0f));
            TEST_EXPECT(Layered.Textures[EMaterialTexture::Transmission] < 0 && Layered.Transmission == 0.0f && !Layered.Routes[EMaterialScalar::Opacity].IsRouted());
        }

        int32 NumWarned = 0;
        for (const FString& Warning : Scene.Warnings)
        {
            NumWarned += Warning.Contains(TEXT("reads its occlusion texture through texture coordinates 1, where its first reads 0")) ? 1 : 0;
            NumWarned += Warning.Contains(TEXT("has a thickness texture, which is left out")) ? 1 : 0;
            NumWarned += Warning.Contains(TEXT("reads its transmission texture through texture coordinates 1, where its first reads 0, which the engine's one set of coordinates can't, so it's left out, and so is the light it lets through")) ? 1 : 0;
            NumWarned += Warning.Contains(TEXT("uses extensions the import leaves out: KHR_materials_clearcoat, VENDOR_thing")) ? 1 : 0;
        }

        TEST_EXPECT(NumWarned == 4);

        // The instanced node places its mesh through an instancer of a child prototype; the plain one places it itself
        TEST_EXPECT(Scene.Nodes.Size() == 3 && Scene.Instancers.Size() == 1);
        if (Scene.Nodes.Size() == 3 && Scene.Instancers.Size() == 1)
        {
            const FImportInstancer& Crowd = Scene.Instancers[0];
            TEST_EXPECT(Scene.Nodes[0].Mesh == 0 && Scene.Nodes[1].Mesh == -1 && Crowd.Node == 1 && Crowd.Prototypes.Size() == 1 && Crowd.Prototypes[0] == 2);
            TEST_EXPECT(Scene.Nodes[2].Parent == 1 && Scene.Nodes[2].Mesh == 0 && Scene.Nodes[2].LocalTransform == FMatrix4::Identity() && Scene.Nodes[2].Materials.Size() == 1);
            TEST_EXPECT(Crowd.ProtoIndices.Size() == 2 && Crowd.Positions[1] == FVector3(4.0f, 5.0f, 6.0f) && Crowd.Scales[1] == FVector3(2.0f, 2.0f, 2.0f));
            TEST_EXPECT(Crowd.Orientations.Size() == 2 && Crowd.Orientations[0] == FVector4(0.0f, 0.0f, 0.0f, 1.0f) && Crowd.Orientations[1] == FVector4(0.5f, 0.5f, 0.5f, 0.5f));
        }

        // Mirrored to left-handed, an instance's Z and its rotation's X and Y turn over; along X, its X and its rotation's Y and Z
        FImportScene Mirrored;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Layered/layered.gltf")), EMeshImportFlags::ForceLeftHanded, Mirrored, Error) && Mirrored.Instancers.Size() == 1);
        if (Mirrored.Instancers.Size() == 1 && Mirrored.Instancers[0].Positions.Size() == 2)
        {
            TEST_EXPECT(Mirrored.Instancers[0].Positions[0] == FVector3(1.0f, 2.0f, -3.0f) && Mirrored.Instancers[0].Orientations[1] == FVector4(-0.5f, -0.5f, 0.5f, 0.5f));
        }

        FImportScene MirroredX;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Layered/layered.gltf")), EMeshImportFlags::InvertAxisX, MirroredX, Error) && MirroredX.Instancers.Size() == 1);
        if (MirroredX.Instancers.Size() == 1 && MirroredX.Instancers[0].Positions.Size() == 2)
        {
            TEST_EXPECT(MirroredX.Instancers[0].Positions[0] == FVector3(-1.0f, 2.0f, 3.0f) && MirroredX.Instancers[0].Orientations[1] == FVector4(0.5f, -0.5f, -0.5f, 0.5f));
        }

        // Masked, its transmission texture on the first coordinates is kept, and the alpha test still reads the base colour's alpha
        FString Masked;
        TEST_EXPECT(ReadText(Root + TEXT("/Layered/layered.gltf"), Masked));
        TEST_EXPECT(ReplaceFirst(Masked, TEXT(R"("name": "Layered",)"), TEXT(R"("name": "Layered", "alphaMode": "MASK",)")));
        TEST_EXPECT(ReplaceFirst(Masked, TEXT(R"("transmissionTexture": { "index": 0, "texCoord": 1 })"), TEXT(R"("transmissionTexture": { "index": 0 })")));
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/masked.gltf"), Masked));
        FImportScene MaskedScene;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Layered/masked.gltf")), EMeshImportFlags::None, MaskedScene, Error) && MaskedScene.Materials.Size() == 1);
        if (MaskedScene.Materials.Size() == 1)
        {
            const FImportMaterial& Material = MaskedScene.Materials[0];
            TEST_EXPECT(Material.Textures[EMaterialTexture::Transmission] >= 0 && Material.Transmission == 1.0f && IsEnumFlagSet(Material.MaterialFlags, EMaterialFlags::EnableAlpha));
            TEST_EXPECT(Material.Routes[EMaterialScalar::Opacity].Texture == EMaterialTexture::Diffuse && Material.Routes[EMaterialScalar::Opacity].Channel == ETextureChannel::A);
        }

        // Instances whose attributes count differently are refused
        FString Uneven;
        TEST_EXPECT(ReadText(Root + TEXT("/Layered/layered.gltf"), Uneven) && ReplaceFirst(Uneven, TEXT(R"("SCALE": 5)"), TEXT(R"("SCALE": 0)")));
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/uneven.gltf"), Uneven));
        FImportScene UnevenScene;
        FString      UnevenError;
        TEST_EXPECT(!Importer.ImportFromFile(FStringView(Root + TEXT("/Layered/uneven.gltf")), EMeshImportFlags::None, UnevenScene, UnevenError) && UnevenError.Contains(TEXT("instances have attributes of different counts")));

        // Imported as assets, the material asset keeps them
        const FString Content = Root + TEXT("/LayeredGame/Content");
        TEST_EXPECT(WritePng(Root + TEXT("/Layered/tex.png")) && File::CreateDirectoryTree(Content));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        TEST_EXPECT(AssetImporter.ImportFile(Root + TEXT("/Layered/layered.gltf"), TEXT("/Project/Layered")).Error == EAssetImportError::None);

        FMaterialAssetData LayeredAsset;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Layered/Materials/Layered.dxrmaterial"), LayeredAsset, Error));
        TEST_EXPECT(LayeredAsset.NormalScale == 0.5f && LayeredAsset.OcclusionStrength == 0.25f && LayeredAsset.Thickness == 0.5f && LayeredAsset.AttenuationDistance == 2.0f);
        TEST_EXPECT(LayeredAsset.AttenuationColor == FFloatColor(0.5f, 0.25f, 1.0f, 1.0f) && LayeredAsset.Filter == EMaterialTextureFilter::Nearest);
    }

    TEST_SECTION(TEXT("Every extension the import applies may be required, instances and volumes among them, but not an image format's"));
    {
        // The layered file above, requiring what it uses that's imported
        FString Required;
        TEST_EXPECT(ReadText(Root + TEXT("/Layered/layered.gltf"), Required));
        TEST_EXPECT(ReplaceFirst(Required, TEXT(R"("asset": { "version": "2.0" },)"),
                                 TEXT(R"("asset": { "version": "2.0" }, "extensionsRequired": [ "EXT_mesh_gpu_instancing", "KHR_materials_volume", "KHR_materials_transmission" ],)")));
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/required.gltf"), Required));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Layered/required.gltf")), EMeshImportFlags::None, Scene, Error) && Scene.Instancers.Size() == 1);

        TEST_EXPECT(WriteText(Root + TEXT("/Layered/basisu.gltf"), FString(TEXT(R"({ "asset": { "version": "2.0" }, "extensionsRequired": [ "KHR_texture_basisu" ] })"))));
        FImportScene Basisu;
        TEST_EXPECT(!Importer.ImportFromFile(FStringView(Root + TEXT("/Layered/basisu.gltf")), EMeshImportFlags::None, Basisu, Error) && Error.Contains(TEXT("requires KHR_texture_basisu")));
    }

    TEST_SECTION(TEXT("Instances are as many as the transforms read hold, whatever another attribute counts, and none without them"));
    {
        // An attribute of the file's own on an accessor without data, which claims two billion
        FString Claimed;
        TEST_EXPECT(ReadText(Root + TEXT("/Layered/layered.gltf"), Claimed));
        TEST_EXPECT(ReplaceFirst(Claimed, TEXT(R"("SCALE": 5 })"), TEXT(R"("SCALE": 5, "_ID": 6 })")));
        TEST_EXPECT(ReplaceFirst(Claimed, TEXT(R"({ "bufferView": 5, "componentType": 5126, "count": 2, "type": "VEC3" })"),
                                 TEXT(R"({ "bufferView": 5, "componentType": 5126, "count": 2, "type": "VEC3" }, { "componentType": 5126, "count": 2147483647, "type": "SCALAR" })")));
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/claimed.gltf"), Claimed));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Layered/claimed.gltf")), EMeshImportFlags::None, Scene, Error));
        TEST_EXPECT(Scene.Instancers.Size() == 1 && Scene.Instancers[0].Positions.Size() == 2);

        // With that attribute alone the mesh isn't placed, and the plain node still places it
        TEST_EXPECT(ReplaceFirst(Claimed, TEXT(R"("TRANSLATION": 3, "ROTATION": 4, "SCALE": 5, "_ID": 6)"), TEXT(R"("_ID": 6)")));
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/unplaced.gltf"), Claimed));
        FImportScene Unplaced;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Layered/unplaced.gltf")), EMeshImportFlags::None, Unplaced, Error));
        TEST_EXPECT(Unplaced.Instancers.IsEmpty() && Unplaced.Nodes.Size() == 2 && Unplaced.Meshes.Size() == 1);
        TEST_EXPECT(Unplaced.Warnings.ContainsWithPredicate([](const FString& Warning) { return Warning.Contains(TEXT("'Crowd' is instanced without a translation, rotation or scale")); }));

        // One transform is enough, the others being the identity
        FString Scaled;
        TEST_EXPECT(ReadText(Root + TEXT("/Layered/layered.gltf"), Scaled) && ReplaceFirst(Scaled, TEXT(R"("TRANSLATION": 3, "ROTATION": 4, "SCALE": 5)"), TEXT(R"("SCALE": 5)")));
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/scaled.gltf"), Scaled));
        FImportScene ScaledScene;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Layered/scaled.gltf")), EMeshImportFlags::None, ScaledScene, Error) && ScaledScene.Instancers.Size() == 1);
        if (ScaledScene.Instancers.Size() == 1 && ScaledScene.Instancers[0].Scales.Size() == 2 && ScaledScene.Instancers[0].Positions.Size() == 2)
        {
            TEST_EXPECT(ScaledScene.Instancers[0].Scales[1] == FVector3(2.0f, 2.0f, 2.0f) && ScaledScene.Instancers[0].Positions[1] == FVector3(0.0f, 0.0f, 0.0f));
        }
    }

    TEST_SECTION(TEXT("A glossiness texture is roughness inverted, whole for a factor of one, and a specular colour the engine lacks is said"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Layered/glossy.gltf"), FString(TEXT(R"({
            "asset": { "version": "2.0" },
            "extensionsUsed": [ "KHR_materials_pbrSpecularGlossiness" ],
            "materials": [
                { "name": "Whole", "extensions": { "KHR_materials_pbrSpecularGlossiness": { "specularFactor": [ 0.04, 0.04, 0.04 ], "specularGlossinessTexture": { "index": 0 } } } },
                { "name": "Half", "extensions": { "KHR_materials_pbrSpecularGlossiness": { "specularFactor": [ 0, 0, 0 ], "glossinessFactor": 0.5, "specularGlossinessTexture": { "index": 0 } } } },
                { "name": "Plain", "extensions": { "KHR_materials_pbrSpecularGlossiness": { "specularFactor": [ 0, 0, 0 ], "glossinessFactor": 0.75 } } },
                { "name": "Gold", "extensions": { "KHR_materials_pbrSpecularGlossiness": { "specularFactor": [ 0.02, 0.8, 0.01 ], "glossinessFactor": 0.75 } } }
            ],
            "textures": [ { "source": 0 } ],
            "images": [ { "uri": "tex.png" } ]
        })"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Layered/glossy.gltf")), EMeshImportFlags::None, Scene, Error) && Scene.Materials.Size() == 4);
        if (Scene.Materials.Size() == 4)
        {
            const FMaterialSourceRoute& Route = Scene.Materials[0].Routes[EMaterialScalar::Roughness];
            TEST_EXPECT(Route.Texture == EMaterialTexture::Specular && Route.Channel == ETextureChannel::A && Route.bInvert);
            TEST_EXPECT(Scene.Materials[0].Roughness == 1.0f && Scene.Materials[0].Textures[EMaterialTexture::Specular] == 0);
            TEST_EXPECT(Scene.Materials[1].Roughness == 1.0f && Scene.Materials[2].Roughness == 0.25f && Scene.Materials[3].Roughness == 0.25f);
        }

        TEST_EXPECT(Scene.Warnings.Size() == 2);
        if (Scene.Warnings.Size() == 2)
        {
            TEST_EXPECT(Scene.Warnings[0].Contains(TEXT("'Half' scales its glossiness texture by 0.5, which the import reads as 1")));
            TEST_EXPECT(Scene.Warnings[1].Contains(TEXT("'Gold' has a specular colour, which the engine doesn't have")));
        }
    }

    TEST_SECTION(TEXT("Primitives of one mesh that share its attributes copy the vertices their triangles use alone, in order, and one without tangents leaves another its own"));
    {
        // Two quads of 8 vertices in one set of attributes, drawn by a primitive each, the second starting at its third vertex; the tangents, along y,
        // aren't those the texture coordinates give, along x
        TArray<uint8> Buffer;
        AppendFloats(Buffer, { 0, 0, 0,  1, 0, 0,  1, 1, 0,  0, 1, 0,  5, 0, 0,  6, 0, 0,  6, 1, 0,  5, 1, 0 });                                         // POSITION @0
        AppendFloats(Buffer, { 0, 0, 1,  0, 0, 1,  0, 0, 1,  0, 0, 1,  0, 0, 1,  0, 0, 1,  0, 0, 1,  0, 0, 1 });                                         // NORMAL @96
        AppendFloats(Buffer, { 0, 0,  1, 0,  1, 1,  0, 1,  0, 0,  1, 0,  1, 1,  0, 1 });                                                                 // TEXCOORD_0 @192
        AppendFloats(Buffer, { 0, 1, 0, 1,  0, 1, 0, 1,  0, 1, 0, 1,  0, 1, 0, 1,  0, 1, 0, 1,  0, 1, 0, 1,  0, 1, 0, 1,  0, 1, 0, 1 });                 // TANGENT @256
        AppendShorts(Buffer, { 0, 1, 2, 0, 2, 3 });                                                                                                      // @384
        AppendShorts(Buffer, { 6, 7, 4, 5, 6, 4 });                                                                                                      // @396
        TEST_EXPECT(WriteBytes(Root + TEXT("/Shared/shared.bin"), Buffer));
        TEST_EXPECT(WriteText(Root + TEXT("/Shared/shared.gltf"), FString(TEXT(R"({
            "asset": { "version": "2.0" },
            "nodes": [ { "mesh": 0 } ],
            "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2, "TANGENT": 3 }, "indices": 4 },
                                          { "attributes": { "POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2 }, "indices": 5 } ] } ],
            "buffers": [ { "uri": "shared.bin", "byteLength": 408 } ],
            "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 96 }, { "buffer": 0, "byteOffset": 96, "byteLength": 96 }, { "buffer": 0, "byteOffset": 192, "byteLength": 64 },
                             { "buffer": 0, "byteOffset": 256, "byteLength": 128 }, { "buffer": 0, "byteOffset": 384, "byteLength": 12 }, { "buffer": 0, "byteOffset": 396, "byteLength": 12 } ],
            "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 8, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 6, 1, 0 ] },
                           { "bufferView": 1, "componentType": 5126, "count": 8, "type": "VEC3" }, { "bufferView": 2, "componentType": 5126, "count": 8, "type": "VEC2" },
                           { "bufferView": 3, "componentType": 5126, "count": 8, "type": "VEC4" }, { "bufferView": 4, "componentType": 5123, "count": 6, "type": "SCALAR" },
                           { "bufferView": 5, "componentType": 5123, "count": 6, "type": "SCALAR" } ]
        })"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Shared/shared.gltf")), EMeshImportFlags::None, Scene, Error) && Scene.Meshes.Size() == 1);
        if (Scene.Meshes.Size() == 1)
        {
            const FMeshData& Mesh = Scene.Meshes[0];
            TEST_EXPECT(Mesh.Vertices.Size() == 8 && Mesh.Indices.Size() == 12 && Mesh.SubMeshes.Size() == 2);
            if (Mesh.Vertices.Size() == 8 && Mesh.Indices.Size() == 12 && Mesh.SubMeshes.Size() == 2)
            {
                const uint32 Expected[] = { 0, 1, 2, 0, 2, 3, 6, 7, 4, 5, 6, 4 };
                for (int32 Index = 0; Index < 12; ++Index)
                {
                    TEST_EXPECT(Mesh.Indices[Index] == Expected[Index]);
                }

                TEST_EXPECT(Mesh.SubMeshes[1].BaseVertex == 4 && Mesh.SubMeshes[1].VertexCount == 4 && Mesh.SubMeshes[1].StartIndex == 6 && Mesh.SubMeshes[1].IndexCount == 6);
                for (int32 Vertex = 0; Vertex < 8; ++Vertex)
                {
                    TEST_EXPECT(Mesh.Vertices[Vertex].Position.X == static_cast<float>(Vertex % 4 == 1 || Vertex % 4 == 2) + (Vertex < 4 ? 0.0f : 5.0f));
                    TEST_EXPECT(Mesh.Vertices[Vertex].Tangent == (Vertex < 4 ? FVector3(0.0f, 1.0f, 0.0f) : FVector3(1.0f, 0.0f, 0.0f)));
                }
            }
        }

        // Asked to, the import calculates every tangent
        FImportScene Recalculated;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Shared/shared.gltf")), EMeshImportFlags::RecalculateTangents, Recalculated, Error) && Recalculated.Meshes.Size() == 1);
        TEST_EXPECT(Recalculated.Meshes.Size() == 1 && Recalculated.Meshes[0].Vertices.Size() == 8 && Recalculated.Meshes[0].Vertices[0].Tangent == FVector3(1.0f, 0.0f, 0.0f));
    }

    TEST_SECTION(TEXT("Nodes come parents first and children in order, a chain of them any length, and one a scene lists twice or under another is placed once"));
    {
        TEST_EXPECT(WriteText(Root + TEXT("/Nodes/order.gltf"), FString(TEXT(R"({ "asset": { "version": "2.0" }, "scenes": [ { "nodes": [ 3, 0, 1, 0, 4 ] } ],
            "nodes": [ { "name": "A", "children": [ 1, 2 ] }, { "name": "B", "children": [ 3 ] }, { "name": "C" }, { "name": "D" }, { "name": "E" } ] })"))));
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Nodes/order.gltf")), EMeshImportFlags::None, Scene, Error) && Scene.Nodes.Size() == 5);
        if (Scene.Nodes.Size() == 5)
        {
            const CHAR_T* const Names[5]   = { TEXT("A"), TEXT("B"), TEXT("D"), TEXT("C"), TEXT("E") };
            const int32         Parents[5] = { -1, 0, 1, 0, -1 };
            for (int32 Index = 0; Index < 5; ++Index)
            {
                TEST_EXPECT(Scene.Nodes[Index].Name == Names[Index] && Scene.Nodes[Index].Parent == Parents[Index]);
            }
        }

        TEST_EXPECT(Scene.Warnings.Size() == 1 && Scene.Warnings[0].Contains(TEXT("lists 3 nodes of its scene more than once, or under another it lists, and each is placed once")));

        // One under a node the scene doesn't list is placed by itself, and one with a listed node further up isn't
        TEST_EXPECT(WriteText(Root + TEXT("/Nodes/inner.gltf"), FString(TEXT(R"({ "asset": { "version": "2.0" }, "scenes": [ { "nodes": [ 2, 3, 4 ] } ],
            "nodes": [ { "name": "A", "children": [ 2 ] }, { "name": "B", "children": [ 4 ] }, { "name": "C", "children": [ 1 ] }, { "name": "D" }, { "name": "E" } ] })"))));
        FImportScene Inner;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Nodes/inner.gltf")), EMeshImportFlags::None, Inner, Error) && Inner.Nodes.Size() == 4);
        if (Inner.Nodes.Size() == 4)
        {
            TEST_EXPECT(Inner.Nodes[0].Name == TEXT("C") && Inner.Nodes[0].Parent == -1 && Inner.Nodes[1].Name == TEXT("B") && Inner.Nodes[1].Parent == 0);
            TEST_EXPECT(Inner.Nodes[2].Name == TEXT("E") && Inner.Nodes[2].Parent == 1 && Inner.Nodes[3].Name == TEXT("D") && Inner.Nodes[3].Parent == -1);
        }

        static constexpr int32 NumLinks = 100000;
        FString Text = TEXT("{ \"asset\": { \"version\": \"2.0\" }, \"nodes\": [ ");
        for (int32 Index = 0; Index + 1 < NumLinks; ++Index)
        {
            Text += FString::Printf(TEXT("{ \"children\": [ %d ] }, "), Index + 1);
        }

        TEST_EXPECT(WriteText(Root + TEXT("/Nodes/chain.gltf"), Text + TEXT("{ \"name\": \"Last\" } ] }")));
        FImportScene Chain;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Nodes/chain.gltf")), EMeshImportFlags::None, Chain, Error) && Chain.Nodes.Size() == NumLinks);
        TEST_EXPECT(Chain.Nodes.Size() == NumLinks && Chain.Nodes.Last().Name == TEXT("Last") && Chain.Nodes.Last().Parent == NumLinks - 2);
    }

    TEST_SECTION(TEXT("What a glTF import leaves out is said: roots outside the scene it takes, an image of neither a URI nor a view, a textured primitive without coordinates, indices not whole triangles"));
    {
        TArray<uint8> Buffer;
        AppendFloats(Buffer, { 0, 0, 0,  1, 0, 0,  0, 1, 0 });
        AppendShorts(Buffer, { 0, 1, 2, 0 });
        TEST_EXPECT(WriteBytes(Root + TEXT("/Said/said.bin"), Buffer));
        TEST_EXPECT(WriteText(Root + TEXT("/Said/said.gltf"), FString(TEXT(R"({
            "asset": { "version": "2.0" },
            "scene": 0,
            "scenes": [ { "nodes": [ 0 ] }, { "nodes": [ 1 ] } ],
            "nodes": [ { "name": "Shown", "mesh": 0 }, { "name": "Elsewhere", "mesh": 0 } ],
            "meshes": [ { "name": "Bare", "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1, "material": 0 } ] } ],
            "materials": [ { "name": "Textured", "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 }, "metallicRoughnessTexture": { "index": 1 } } } ],
            "textures": [ { "source": 0 }, { "source": 1 } ],
            "images": [ { "uri": "tex.png" }, { "name": "Nowhere" } ],
            "buffers": [ { "uri": "said.bin", "byteLength": 44 } ],
            "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 36 }, { "buffer": 0, "byteOffset": 36, "byteLength": 8 } ],
            "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
                           { "bufferView": 1, "componentType": 5123, "count": 4, "type": "SCALAR" } ]
        })"))));

        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Said/said.gltf")), EMeshImportFlags::None, Scene, Error) && Scene.Nodes.Size() == 1);
        const auto Said = [&Scene](const CHAR_T* Part)
        {
            return Scene.Warnings.ContainsWithPredicate([Part](const FString& Warning) { return Warning.Contains(Part); });
        };

        TEST_EXPECT(Said(TEXT("has 2 scenes, of which the import takes the default, so 1 root nodes outside it are left out")));
        TEST_EXPECT(Said(TEXT("Image 1 of")) && Said(TEXT("has neither a URI nor a buffer view, so it's left out")));
        TEST_EXPECT(Said(TEXT("'Bare' has a primitive of a textured material without texture coordinates")));
        TEST_EXPECT(Said(TEXT("'Bare' has a primitive of 4 indices, not whole triangles, so its last 1 are left out")));
    }

    TEST_SECTION(TEXT("Materials alike in name and in all they hold are written once, as are prototypes two instancers bake alike; a material of the name that differs, or alike but named otherwise, is its own, as is a prototype of its"));
    {
        TArray<uint8> Buffer;
        AppendFloats(Buffer, { 0, 0, 0,  1, 0, 0,  0, 1, 0 });
        AppendFloats(Buffer, { 0, 0, 0,  5, 0, 0 });
        TEST_EXPECT(WriteBytes(Root + TEXT("/Alike/alike.bin"), Buffer));
        TEST_EXPECT(WriteText(Root + TEXT("/Alike/alike.gltf"), FString(TEXT(R"({
            "asset": { "version": "2.0" },
            "extensionsUsed": [ "EXT_mesh_gpu_instancing" ],
            "scenes": [ { "nodes": [ 0, 1, 2, 3, 4 ] } ],
            "nodes": [ { "name": "Second", "mesh": 1 }, { "name": "Third", "mesh": 2 },
                       { "name": "CrowdA", "mesh": 0, "extensions": { "EXT_mesh_gpu_instancing": { "attributes": { "TRANSLATION": 1 } } } },
                       { "name": "CrowdB", "mesh": 0, "extensions": { "EXT_mesh_gpu_instancing": { "attributes": { "TRANSLATION": 1 } } } },
                       { "name": "CrowdC", "mesh": 3, "extensions": { "EXT_mesh_gpu_instancing": { "attributes": { "TRANSLATION": 1 } } } } ],
            "meshes": [ { "name": "First", "primitives": [ { "attributes": { "POSITION": 0 }, "material": 0 } ] },
                        { "name": "Second", "primitives": [ { "attributes": { "POSITION": 0 }, "material": 1 } ] },
                        { "name": "Third", "primitives": [ { "attributes": { "POSITION": 0 }, "material": 2 } ] },
                        { "name": "Fourth", "primitives": [ { "attributes": { "POSITION": 0 }, "material": 3 } ] } ],
            "materials": [ { "name": "Leaf", "pbrMetallicRoughness": { "baseColorFactor": [ 1, 0, 0, 1 ] } },
                           { "name": "Leaf", "pbrMetallicRoughness": { "baseColorFactor": [ 1, 0, 0, 1 ] } },
                           { "name": "Leaf", "pbrMetallicRoughness": { "baseColorFactor": [ 0, 1, 0, 1 ] } },
                           { "name": "Bark", "pbrMetallicRoughness": { "baseColorFactor": [ 1, 0, 0, 1 ] } } ],
            "buffers": [ { "uri": "alike.bin", "byteLength": 60 } ],
            "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 36 }, { "buffer": 0, "byteOffset": 36, "byteLength": 24 } ],
            "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
                           { "bufferView": 1, "componentType": 5126, "count": 2, "type": "VEC3" } ]
        })"))));

        const FString Content = Root + TEXT("/AlikeGame/Content");
        TEST_EXPECT(File::CreateDirectoryTree(Content));
        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter AssetImporter(Mounts);
        AssetImporter.RegisterFactory(TextureFactory);
        AssetImporter.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        const FAssetImportResult Result = AssetImporter.ImportFile(Root + TEXT("/Alike/alike.gltf"), TEXT("/Project/Alike"));
        TEST_EXPECT(Result.Error == EAssetImportError::None);

        int32 NumMaterials  = 0;
        int32 NumPrototypes = 0;
        for (const FString& Written : Result.WrittenAssets)
        {
            NumMaterials  += Written.StartsWith(TEXT("/Project/Alike/Materials/")) ? 1 : 0;
            NumPrototypes += Written.StartsWith(TEXT("/Project/Alike/Meshes/Crowd")) ? 1 : 0;
        }

        // Bark, alike to the first Leaf but named otherwise, is its own, and so is the prototype of it, as long as the first's but not alike
        TEST_EXPECT(NumMaterials == 3 && NumPrototypes == 2);

        // The second mesh's slot is the first's material, the third's the other Leaf
        const auto ReadPayload = [](const FString& DiskPath, TArray64<uint8>& OutData)
        {
            FAssetFileReader Reader;
            FString          Error;
            return Reader.Open(DiskPath, Error) && Reader.ReadChunk(AssetChunk::Data, OutData, Error);
        };

        TArray64<uint8> Data;
        FMeshAssetData  Second;
        FMeshAssetData  Third;
        FString         Error;
        TEST_EXPECT(ReadPayload(Content + TEXT("/Alike/Meshes/Second.dxrasset"), Data) && MeshAssets::Read(Data, Second, Error) && Second.MaterialSlots.Size() == 1);
        TEST_EXPECT(ReadPayload(Content + TEXT("/Alike/Meshes/Third.dxrasset"), Data) && MeshAssets::Read(Data, Third, Error) && Third.MaterialSlots.Size() == 1);
        TEST_EXPECT(Second.MaterialSlots.Size() == 1 && Second.MaterialSlots[0].Material.GetPath().Equals(TEXT("/Project/Alike/Materials/Leaf.dxrmaterial")));
        TEST_EXPECT(Third.MaterialSlots.Size() == 1 && Third.MaterialSlots[0].Material.GetPath().Equals(TEXT("/Project/Alike/Materials/Leaf_2.dxrmaterial")));

        // Both instance lists place the one prototype
        FInstanceListAssetData CrowdA;
        FInstanceListAssetData CrowdB;
        TEST_EXPECT(ReadPayload(Content + TEXT("/Alike/Instances/CrowdA.dxrasset"), Data) && InstanceListAssets::Read(Data, CrowdA, Error) && CrowdA.Prototypes.Size() == 1);
        TEST_EXPECT(ReadPayload(Content + TEXT("/Alike/Instances/CrowdB.dxrasset"), Data) && InstanceListAssets::Read(Data, CrowdB, Error) && CrowdB.Prototypes.Size() == 1);
        TEST_EXPECT(CrowdA.Prototypes.Size() == 1 && CrowdB.Prototypes.Size() == 1 && CrowdA.Prototypes[0].GetGuid() == CrowdB.Prototypes[0].GetGuid() && CrowdA.Prototypes[0].GetGuid().IsValid());
        FInstanceListAssetData CrowdC;
        TEST_EXPECT(ReadPayload(Content + TEXT("/Alike/Instances/CrowdC.dxrasset"), Data) && InstanceListAssets::Read(Data, CrowdC, Error) && CrowdC.Prototypes.Size() == 1);
        TEST_EXPECT(CrowdC.Prototypes.Size() == 1 && CrowdA.Prototypes.Size() == 1 && !(CrowdC.Prototypes[0].GetGuid() == CrowdA.Prototypes[0].GetGuid()));
    }

    TEST_SECTION(TEXT("The Khronos samples under DXR_GLTF_SAMPLES import as Blender reads them, by write_khronos_references.py, and MeshoptCubeTest as the uncompressed fallback gltfpack wrote"));
    {
        FString    Samples;
        FJsonValue References;
        if (!FPlatformMisc::GetEnvironmentVariable(TEXT("DXR_GLTF_SAMPLES"), Samples) || Samples.IsEmpty())
        {
            LOG_INFO("[GLTFImporterTests] Skipped the Khronos samples: DXR_GLTF_SAMPLES names no folder");
        }
        else
        {
            TEST_EXPECT(Json::LoadFromFile(Samples + TEXT("/khronos_references.json"), References) && References.IsObject());

            // Each of Blender's readings is one of the materials of its name: transmission or its texture, the index of refraction, a mask's
            // cutoff on the base colour's alpha, emission and a base colour texture
            FImportScene Transmission;
            FString      Error;
            TEST_EXPECT(Importer.ImportFromFile(FStringView(FindKhronosSample(Samples, TEXT("TransmissionTest"), TEXT("glTF"))), EMeshImportFlags::None, Transmission, Error));
            const FJsonValue* Readings = References.Find(TEXT("TransmissionTest"));
            TEST_EXPECT(Readings && Readings->IsArray() && Readings->Num() == Transmission.Materials.Size());
            TArray<bool> bMatched(Transmission.Materials.Size(), false);
            for (int32 Index = 0; Readings && Readings->IsArray() && Index < Readings->Num(); ++Index)
            {
                const FJsonValue& Reading = (*Readings)[Index];
                const FString     Name    = Reading.Find(TEXT("name"))->GetStringOr(TEXT(""));
                bool bFound = false;
                for (int32 MaterialIndex = 0; MaterialIndex < Transmission.Materials.Size() && !bFound; ++MaterialIndex)
                {
                    const FImportMaterial& Material = Transmission.Materials[MaterialIndex];
                    const FJsonValue&      Light    = *Reading.Find(TEXT("transmission"));
                    const FJsonValue&      Cutoff   = *Reading.Find(TEXT("mask_cutoff"));
                    const FJsonValue&      Emission = *Reading.Find(TEXT("emission"));
                    const FVector3         Emitted  = Material.EmissiveColor * Material.EmissiveIntensity;
                    const bool bMasked = IsEnumFlagSet(Material.MaterialFlags, EMaterialFlags::EnableAlpha);
                    const bool bSame   = !bMatched[MaterialIndex] && Material.Name == Name && IsNear(Material.IndexOfRefraction, static_cast<float>(Reading.Find(TEXT("ior"))->GetDoubleOr(0.0)))
                        && (Light.IsString() ? Material.Textures[EMaterialTexture::Transmission] >= 0 && Material.Transmission == 1.0f
                                             : Material.Textures[EMaterialTexture::Transmission] < 0 && IsNear(Material.Transmission, static_cast<float>(Light.GetDoubleOr(-1.0))))
                        && (Cutoff.IsNull() ? !bMasked
                                            : bMasked && IsNear(0.5f / Material.Opacity, static_cast<float>(Cutoff.GetDoubleOr(0.0))) && Material.Routes[EMaterialScalar::Opacity].Texture == EMaterialTexture::Diffuse)
                        && (Emission.IsString() ? Material.Textures[EMaterialTexture::Emissive] >= 0
                                                : Material.Textures[EMaterialTexture::Emissive] < 0 && Emission.IsArray() && Emission.Num() == 3 && IsNear(Emitted.X, static_cast<float>(Emission[0].GetDoubleOr(-1.0)))
                                                  && IsNear(Emitted.Y, static_cast<float>(Emission[1].GetDoubleOr(-1.0))) && IsNear(Emitted.Z, static_cast<float>(Emission[2].GetDoubleOr(-1.0))))
                        && (Material.Textures[EMaterialTexture::Diffuse] >= 0) == Reading.Find(TEXT("base_colour_texture"))->GetBoolOr(false);
                    bMatched[MaterialIndex] = bMatched[MaterialIndex] || bSame;
                    bFound = bSame;
                }

                TEST_EXPECT(bFound);
                if (!bFound)
                {
                    LOG_ERROR("[GLTFImporterTests]: TransmissionTest has no '%s' as Blender reads it, %s", *Name, *Json::ToString(Reading, EJsonWriteFlags::None));
                }
            }

            // Blender reads the base colour through the first coordinates and the emission through the second, which the import leaves out
            // with its light, as the engine has one set
            FImportScene MultiUV;
            TEST_EXPECT(Importer.ImportFromFile(FStringView(FindKhronosSample(Samples, TEXT("MultiUVTest"), TEXT("glTF"))), EMeshImportFlags::None, MultiUV, Error) && MultiUV.Materials.Size() == 1);
            const FJsonValue* Coordinates = References.Find(TEXT("MultiUVTest"));
            const FJsonValue* Sets        = Coordinates ? Coordinates->Find(TEXT("Material")) : nullptr;
            TEST_EXPECT(Sets && Sets->Find(TEXT("Base Color")) && Sets->Find(TEXT("Emission Color")));
            if (MultiUV.Materials.Size() == 1 && Sets && Sets->Find(TEXT("Base Color")) && Sets->Find(TEXT("Emission Color")))
            {
                const FImportMaterial& Material = MultiUV.Materials[0];
                TEST_EXPECT(Sets->Find(TEXT("Base Color"))->GetInt64Or(-1) == 0 && Material.Textures[EMaterialTexture::Diffuse] >= 0);
                TEST_EXPECT(Sets->Find(TEXT("Emission Color"))->GetInt64Or(-1) == 1 && Material.Textures[EMaterialTexture::Emissive] < 0 && Material.EmissiveColor == FVector3(0.0f, 0.0f, 0.0f));
                bool bWarned = false;
                for (const FString& Warning : MultiUV.Warnings)
                {
                    bWarned = bWarned || Warning.Contains(TEXT("reads its emissive texture through texture coordinates 1, where its first reads 0, which the engine's one set of coordinates can't, so it's left out, and so is the light it gives off"));
                }

                TEST_EXPECT(bWarned);
            }

            // Every instance stands where Blender places it: a point goes through the prototype, the instance's scale, turn and move, then the node
            FImportScene Instancing;
            TEST_EXPECT(Importer.ImportFromFile(FStringView(FindKhronosSample(Samples, TEXT("SimpleInstancing"), TEXT("glTF"))), EMeshImportFlags::None, Instancing, Error) && Instancing.Instancers.Size() == 1);
            const FJsonValue* Placements = References.Find(TEXT("SimpleInstancing"));
            if (Instancing.Instancers.Size() == 1 && Placements && Placements->IsArray())
            {
                const FImportInstancer& Instancer = Instancing.Instancers[0];
                TEST_EXPECT(Instancer.Positions.Size() == Placements->Num() && Instancer.Prototypes.Size() == 1);
                const FMatrix4 NodeWorld = ImportScenes::GetWorldTransform(Instancing, Instancer.Node);
                const FMatrix4 Prototype = Instancer.Prototypes.Size() == 1 ? Instancing.Nodes[Instancer.Prototypes[0]].LocalTransform : FMatrix4::Identity();
                int32 NumOff = 0;
                for (int32 Instance = 0; Instance < Instancer.Positions.Size() && Instance < Placements->Num(); ++Instance)
                {
                    const FJsonValue& Placement = (*Placements)[Instance];
                    for (const FVector3& Point : { FVector3(0.0f, 0.0f, 0.0f), FVector3(1.0f, 0.0f, 0.0f), FVector3(0.0f, 1.0f, 0.0f), FVector3(0.0f, 0.0f, 1.0f) })
                    {
                        const FVector3 Ours = NodeWorld.TransformCoord(Instancer.Positions[Instance] + RotateByQuaternion(Instancer.Orientations[Instance], Instancer.Scales[Instance] * Prototype.TransformCoord(Point)));
                        float Theirs[3];
                        for (int32 Row = 0; Row < 3; ++Row)
                        {
                            Theirs[Row] = static_cast<float>(Placement[Row * 4 + 0].GetDoubleOr(0.0) * Point.X + Placement[Row * 4 + 1].GetDoubleOr(0.0) * Point.Y + Placement[Row * 4 + 2].GetDoubleOr(0.0) * Point.Z + Placement[Row * 4 + 3].GetDoubleOr(0.0));
                        }

                        NumOff += (Ours - FVector3(Theirs[0], Theirs[1], Theirs[2])).GetLength() < 1.0e-4f ? 0 : 1;
                    }
                }

                TEST_EXPECT(NumOff == 0);
            }

            // The fallback buffer holds what the compressed views decode to: without the extension on its views and buffers, the views read it
            const FString Compressed   = FindKhronosSample(Samples, TEXT("MeshoptCubeTest"), TEXT("glTF-Meshopt"));
            const FString WithFallback = FindKhronosSample(Samples, TEXT("MeshoptCubeTest"), TEXT("glTF"));
            FJsonValue    Document;
            TEST_EXPECT(Json::LoadFromFile(WithFallback, Document) && Document.Find(TEXT("bufferViews")) && Document.Find(TEXT("buffers")));
            if (Document.Find(TEXT("bufferViews")) && Document.Find(TEXT("buffers")))
            {
                for (const CHAR_T* Array : { TEXT("bufferViews"), TEXT("buffers") })
                {
                    FJsonValue& Entries = *Document.Find(Array);
                    for (int32 Entry = 0; Entry < Entries.Num(); ++Entry)
                    {
                        Entries[Entry].RemoveMember(TEXT("extensions"));
                    }
                }

                const FString Folder = File::GetDirectoryOf(WithFallback);
                TEST_EXPECT(File::CreateDirectoryTree(Root + TEXT("/Khronos")) && Json::SaveToFile(Root + TEXT("/Khronos/MeshoptCubeTest.gltf"), Document));
                TEST_EXPECT(FPlatformFile::CopyFile(*(Folder + TEXT("/MeshoptCubeTest.bin")), *(Root + TEXT("/Khronos/MeshoptCubeTest.bin")), true));
                TEST_EXPECT(FPlatformFile::CopyFile(*(Folder + TEXT("/MeshoptCubeTestFallback.bin")), *(Root + TEXT("/Khronos/MeshoptCubeTestFallback.bin")), true));
            }

            FImportScene Plain;
            FImportScene Decoded;
            TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/Khronos/MeshoptCubeTest.gltf")), EMeshImportFlags::None, Plain, Error) && Plain.Meshes.Size() > 0);
            TEST_EXPECT(Importer.ImportFromFile(FStringView(Compressed), EMeshImportFlags::None, Decoded, Error) && Decoded.Meshes.Size() == Plain.Meshes.Size());
            for (int32 Mesh = 0; Mesh < Plain.Meshes.Size() && Mesh < Decoded.Meshes.Size(); ++Mesh)
            {
                // The triangle codec may start a triangle at another corner, keeping its winding
                const FMeshData& A = Plain.Meshes[Mesh];
                const FMeshData& B = Decoded.Meshes[Mesh];
                bool bMatches = A.Indices.Size() == B.Indices.Size() && A.Vertices.Size() == B.Vertices.Size();
                for (int32 Triangle = 0; bMatches && Triangle < A.Indices.Size() / 3; ++Triangle)
                {
                    bool bRotated = false;
                    for (int32 Rotation = 0; Rotation < 3 && !bRotated; ++Rotation)
                    {
                        bRotated = true;
                        for (int32 Corner = 0; Corner < 3; ++Corner)
                        {
                            const FSourceVertex& P = A.Vertices[A.Indices[Triangle * 3 + Corner]];
                            const FSourceVertex& Q = B.Vertices[B.Indices[Triangle * 3 + (Corner + Rotation) % 3]];
                            bRotated = bRotated && P.Position == Q.Position && P.Normal == Q.Normal && P.TexCoord == Q.TexCoord;
                        }
                    }

                    bMatches = bRotated;
                }

                TEST_EXPECT(bMatches);
                if (!bMatches)
                {
                    LOG_ERROR("[GLTFImporterTests]: MeshoptCubeTest's mesh '%s' decodes otherwise than its fallback", *B.Name);
                }
            }
        }
    }

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
