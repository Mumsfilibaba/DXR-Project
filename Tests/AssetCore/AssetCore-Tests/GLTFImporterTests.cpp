#include "GLTFImporterTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAsset.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/ModelImporters/GLTFImporter.h>
#include <Core/Containers/StringConversion.h>
#include <Core/Filesystem/File.h>
#include <Core/Image/PngWriter.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>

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

    FPngWriter Writer;
    return Writer.WriteToFile(Filename, FImageView(Pixels.Data(), 4, 4));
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
        TEST_EXPECT(GetWarningsBesidesCompression(Result.Warnings).IsEmpty());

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
        const FString Fixtures = Paths::GetEngineDir() + TEXT("/Tests/SourceFormats/SourceFormats-Tests/Fixtures/GLTF/");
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

    File::DeleteDirectoryTree(Root);
    TEST_END();
}
