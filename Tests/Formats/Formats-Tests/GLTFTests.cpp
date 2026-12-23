#include "FormatsTests.h"

#include <Core/Containers/StringConversion.h>
#include <Core/Filesystem/File.h>
#include <Core/Memory/Memory.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Base64.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatGLTF/GLTF.h>
#include <FormatGLTF/Meshopt.h>

#include "TestCommon/TestMacros.h"

#include <cstring>

static void AppendUint32(TArray64<uint8>& Bytes, uint32 Value)
{
    for (int32 Shift = 0; Shift < 32; Shift += 8)
    {
        Bytes.Add(static_cast<uint8>(Value >> Shift));
    }
}

template<typename ValueType>
static void AppendValue(TArray64<uint8>& Bytes, ValueType Value)
{
    uint8 Raw[sizeof(ValueType)];
    Memory::Memcpy(Raw, &Value, sizeof(ValueType));
    Bytes.Append(Raw, static_cast<int64>(sizeof(ValueType)));
}

// A binary glTF file of a JSON chunk and a BIN chunk, each padded to four bytes as the specification has them
static TArray64<uint8> MakeGLB(const char* Json, const TArray64<uint8>& Binary, uint32 Version = 2)
{
    TArray64<uint8> Text;
    Text.Append(reinterpret_cast<const uint8*>(Json), static_cast<int64>(std::strlen(Json)));
    while (Text.Size() % 4 != 0)
    {
        Text.Add(' ');
    }

    TArray64<uint8> Chunk = Binary;
    while (Chunk.Size() % 4 != 0)
    {
        Chunk.Add(0);
    }

    TArray64<uint8> Bytes;
    AppendUint32(Bytes, 0x46546C67);
    AppendUint32(Bytes, Version);
    AppendUint32(Bytes, static_cast<uint32>(12 + 8 + Text.Size() + 8 + Chunk.Size()));
    AppendUint32(Bytes, static_cast<uint32>(Text.Size()));
    AppendUint32(Bytes, 0x4E4F534A);
    Bytes.Append(Text.Data(), Text.Size());
    AppendUint32(Bytes, static_cast<uint32>(Chunk.Size()));
    AppendUint32(Bytes, 0x004E4942);
    Bytes.Append(Chunk.Data(), Chunk.Size());
    return Bytes;
}

static bool ReadText(const char* Json, FGLTFDocument& OutDocument, FString& OutError)
{
    return GLTF::Read(reinterpret_cast<const uint8*>(Json), static_cast<int64>(std::strlen(Json)), OutDocument, OutError);
}

static bool GLTFRefusesWith(const char* Json, const CHAR_T* Expected)
{
    FGLTFDocument Document;
    FString       Error;
    return !ReadText(Json, Document, Error) && Error.Contains(Expected);
}

static bool IsNear(float Value, float Expected)
{
    return Value > Expected - 1.0e-6f && Value < Expected + 1.0e-6f;
}

// Positions as floats, indices as shorts, normals as normalized bytes four apart, coordinates as normalized shorts, a matrix of bytes with
// its columns padded, and sparse indices and values
static TArray64<uint8> MakeAccessorBuffer()
{
    TArray64<uint8> Bytes;
    const float Positions[] = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
    for (float Value : Positions)
    {
        AppendValue(Bytes, Value);
    }

    for (uint16 Index : { uint16(0), uint16(1), uint16(2), uint16(0) })
    {
        AppendValue(Bytes, Index);
    }

    const int8 Normals[] = { 0, 0, 127, 0, 0, 0, -128, 0, 127, -127, 0, 0 };
    for (int8 Value : Normals)
    {
        AppendValue(Bytes, Value);
    }

    for (uint16 Value : { uint16(0), uint16(65535), uint16(32768), uint16(0), uint16(65535), uint16(65535) })
    {
        AppendValue(Bytes, Value);
    }

    for (uint8 Value : { uint8(1), uint8(2), uint8(0), uint8(0), uint8(3), uint8(4), uint8(0), uint8(0) })
    {
        AppendValue(Bytes, Value);
    }

    for (uint8 Value : { uint8(2), uint8(0), uint8(0), uint8(0) })
    {
        AppendValue(Bytes, Value);
    }

    for (float Value : { 9.0f, 9.0f, 9.0f, 7.0f, 7.0f, 7.0f })
    {
        AppendValue(Bytes, Value);
    }

    return Bytes;
}

static const char ACCESSOR_JSON[] = R"JSON({
  "asset": { "version": "2.0", "generator": "hand" },
  "buffers": [ { "byteLength": 104 } ],
  "bufferViews": [
    { "buffer": 0, "byteOffset": 0, "byteLength": 36 },
    { "buffer": 0, "byteOffset": 36, "byteLength": 8 },
    { "buffer": 0, "byteOffset": 44, "byteLength": 12, "byteStride": 4 },
    { "buffer": 0, "byteOffset": 56, "byteLength": 12 },
    { "buffer": 0, "byteOffset": 68, "byteLength": 8 },
    { "buffer": 0, "byteOffset": 76, "byteLength": 4 },
    { "buffer": 0, "byteOffset": 80, "byteLength": 24 }
  ],
  "accessors": [
    { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0] },
    { "bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR" },
    { "bufferView": 2, "componentType": 5120, "normalized": true, "count": 3, "type": "VEC3" },
    { "bufferView": 3, "componentType": 5123, "normalized": true, "count": 3, "type": "VEC2" },
    { "bufferView": 4, "componentType": 5121, "count": 1, "type": "MAT2" },
    { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
      "sparse": { "count": 2, "indices": { "bufferView": 5, "componentType": 5121 }, "values": { "bufferView": 6 } } },
    { "componentType": 5126, "count": 2, "type": "SCALAR" },
    { "bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3" },
    { "bufferView": 0, "byteOffset": 4, "componentType": 5126, "count": 2, "type": "SCALAR" }
  ]
})JSON";

static const char SCENE_JSON[] = R"JSON({
  "asset": { "version": "2.0" },
  "extensionsUsed": [ "KHR_lights_punctual", "KHR_materials_variants", "EXT_mesh_gpu_instancing", "KHR_texture_transform", "KHR_materials_clearcoat", "VENDOR_unknown",
                      "KHR_materials_volume", "KHR_materials_specular", "KHR_texture_basisu", "KHR_draco_mesh_compression", "EXT_meshopt_compression" ],
  "extensionsRequired": [ "KHR_lights_punctual" ],
  "extensions": {
    "KHR_lights_punctual": { "lights": [ { "type": "spot", "color": [1, 0.5, 0], "intensity": 3, "range": 10, "spot": { "innerConeAngle": 0.25, "outerConeAngle": 0.5 } },
                                         { "type": "directional", "name": "Sun" } ] },
    "KHR_materials_variants": { "variants": [ { "name": "Red" }, { "name": "Blue" } ] }
  },
  "buffers": [ { "byteLength": 4, "uri": "data:application/octet-stream;base64,AAECAw==" }, { "byteLength": 8, "uri": "far%20away.bin" } ],
  "bufferViews": [ { "buffer": 0, "byteLength": 4 },
                   { "buffer": 1, "byteLength": 8, "extensions": { "EXT_meshopt_compression": { "buffer": 0, "byteOffset": 1, "byteLength": 3, "byteStride": 4, "count": 2, "mode": "ATTRIBUTES", "filter": "OCTAHEDRAL" } } } ],
  "accessors": [ { "bufferView": 0, "componentType": 5121, "count": 4, "type": "SCALAR" } ],
  "images": [ { "uri": "base%20colour.png", "name": "Base" }, { "bufferView": 0, "mimeType": "image/jpeg" } ],
  "samplers": [ { "magFilter": 9729, "minFilter": 9987, "wrapS": 33071, "wrapT": 33648 } ],
  "textures": [ { "source": 0, "sampler": 0 }, { "extensions": { "KHR_texture_basisu": { "source": 1 } } } ],
  "materials": [ {
    "name": "Coated",
    "pbrMetallicRoughness": { "baseColorFactor": [0.5, 0.25, 1, 0.75], "metallicFactor": 0.2, "roughnessFactor": 0.3,
                              "baseColorTexture": { "index": 0, "texCoord": 1, "extensions": { "KHR_texture_transform": { "offset": [0.5, 0.25], "rotation": 1.5, "scale": [2, 3], "texCoord": 0 } } } },
    "normalTexture": { "index": 0, "scale": 0.5 },
    "occlusionTexture": { "index": 0, "strength": 0.25 },
    "emissiveFactor": [1, 2, 3],
    "alphaMode": "MASK", "alphaCutoff": 0.3, "doubleSided": true,
    "extras": { "author": "hand" },
    "extensions": {
      "KHR_materials_clearcoat": { "clearcoatFactor": 0.75, "clearcoatRoughnessFactor": 0.125, "clearcoatNormalTexture": { "index": 0, "scale": 2 } },
      "KHR_materials_volume": { "thicknessFactor": 0.5, "attenuationDistance": 2, "attenuationColor": [0.5, 0.5, 0.25] },
      "KHR_materials_specular": { "specularFactor": 0.5, "specularColorFactor": [1, 0, 0] },
      "KHR_materials_sheen": { "sheenColorFactor": [0.1, 0.2, 0.3], "sheenRoughnessFactor": 0.4 },
      "KHR_materials_iridescence": { "iridescenceFactor": 1, "iridescenceThicknessMaximum": 500 },
      "KHR_materials_anisotropy": { "anisotropyStrength": 0.6, "anisotropyRotation": 0.7 },
      "KHR_materials_dispersion": { "dispersion": 0.1 },
      "KHR_materials_diffuse_transmission": { "diffuseTransmissionFactor": 0.2 },
      "KHR_materials_emissive_strength": { "emissiveStrength": 5 },
      "KHR_materials_ior": { "ior": 1.33 },
      "KHR_materials_transmission": { "transmissionFactor": 0.9 },
      "KHR_materials_unlit": {},
      "KHR_materials_pbrSpecularGlossiness": { "diffuseFactor": [0.1, 0.2, 0.3, 0.4], "glossinessFactor": 0.6 }
    } }, { "name": "Plain" } ],
  "meshes": [ { "name": "Shape", "weights": [0.5], "primitives": [ {
    "attributes": { "POSITION": 0, "TEXCOORD_1": 0 }, "indices": 0, "material": 0, "mode": 5,
    "targets": [ { "POSITION": 0 } ],
    "extensions": { "KHR_draco_mesh_compression": { "bufferView": 0, "attributes": { "POSITION": 3 } },
                    "KHR_materials_variants": { "mappings": [ { "material": 1, "variants": [1] } ] } } } ] } ],
  "cameras": [ { "type": "perspective", "perspective": { "yfov": 0.8, "znear": 0.1 } }, { "type": "orthographic", "orthographic": { "xmag": 2, "ymag": 1, "znear": 0.5, "zfar": 50 } } ],
  "nodes": [
    { "name": "Root", "children": [1, 2], "matrix": [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 5, 6, 7, 1] },
    { "translation": [1, 2, 3], "rotation": [0, 0, 0.70710678, 0.70710678], "scale": [2, 2, 2], "mesh": 0, "weights": [0.25], "camera": 1 },
    { "extensions": { "KHR_lights_punctual": { "light": 0 }, "EXT_mesh_gpu_instancing": { "attributes": { "TRANSLATION": 0 } } }, "skin": 0 }
  ],
  "skins": [ { "joints": [0, 2], "skeleton": 0, "inverseBindMatrices": 0 } ],
  "animations": [ { "name": "Spin", "samplers": [ { "input": 0, "output": 0, "interpolation": "STEP" } ], "channels": [ { "sampler": 0, "target": { "node": 1, "path": "rotation" } } ] } ],
  "scenes": [ { "nodes": [0] }, { "name": "Other" } ],
  "scene": 1,
  "extras": { "note": 1 }
})JSON";

bool GLTF_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A binary file's chunks are read, and its accessors as floats: normalized integers as fractions, signed ones not below -1, strides, a matrix's padded columns and sparse values"));
    {
        const TArray64<uint8> Bytes = MakeGLB(ACCESSOR_JSON, MakeAccessorBuffer());
        FGLTFDocument         Document;
        FString               Error;
        TEST_EXPECT(GLTF::IsBinary(Bytes.Data(), Bytes.Size()) && GLTF::Read(Bytes.Data(), Bytes.Size(), Document, Error));
        TEST_EXPECT(Document.Generator == TEXT("hand") && Document.Buffers.Size() == 1 && Document.Buffers[0].bLoaded && Document.Buffers[0].Data.Size() == 104);
        TEST_EXPECT(Document.Accessors.Size() == 9 && Document.Accessors[0].Max.Size() == 3 && Document.Accessors[0].Max[1] == 1.0);
        if (Document.Accessors.Size() != 9)
        {
            TEST_END();
        }

        TArray<float>  Values;
        TArray<uint32> Indices;
        TEST_EXPECT(GLTF::ReadFloats(Document, 0, 3, Values, Error) && Values.Size() == 9 && Values[3] == 1.0f && Values[7] == 1.0f);
        TEST_EXPECT(GLTF::ReadIndices(Document, 1, Indices, Error) && Indices.Size() == 3 && Indices[0] == 0 && Indices[2] == 2);
        TEST_EXPECT(GLTF::ReadFloats(Document, 2, 3, Values, Error) && Values.Size() == 9 && Values[2] == 1.0f && Values[5] == -1.0f && Values[6] == 1.0f && Values[7] == -1.0f);
        TEST_EXPECT(GLTF::ReadFloats(Document, 3, 2, Values, Error) && Values.Size() == 6 && Values[1] == 1.0f && IsNear(Values[2], 32768.0f / 65535.0f) && Values[5] == 1.0f);
        TEST_EXPECT(GLTF::ReadFloats(Document, 4, 4, Values, Error) && Values.Size() == 4 && Values[0] == 1.0f && Values[1] == 2.0f && Values[2] == 3.0f && Values[3] == 4.0f);
        TEST_EXPECT(GLTF::ReadFloats(Document, 5, 3, Values, Error) && Values.Size() == 9 && Values[0] == 7.0f && Values[3] == 1.0f && Values[6] == 9.0f && Values[8] == 9.0f);
        TEST_EXPECT(GLTF::ReadFloats(Document, 6, 1, Values, Error) && Values.Size() == 2 && Values[0] == 0.0f && Values[1] == 0.0f);
        TEST_EXPECT(GLTF::ReadFloats(Document, 8, 1, Values, Error) && Values.Size() == 2 && Values[0] == 0.0f && Values[1] == 0.0f);

        // Another number of components, an accessor past its view, and indices that aren't unsigned integers are refused
        TEST_EXPECT(!GLTF::ReadFloats(Document, 0, 2, Values, Error) && Error.Contains(TEXT("accessor 0 has 3 components where 2 are read")));
        TEST_EXPECT(!GLTF::ReadFloats(Document, 7, 3, Values, Error) && Error.Contains(TEXT("accessor 7 runs past its buffer view")));
        TEST_EXPECT(!GLTF::ReadIndices(Document, 0, Indices, Error) && Error.Contains(TEXT("accessor 0 isn't indices")));
    }

    TEST_SECTION(TEXT("Every object and extension of a text file is read, data URIs decoded and files left to LoadBuffers, which decodes their URIs"));
    {
        FGLTFDocument Document;
        FString       Error;
        TEST_EXPECT(ReadText(SCENE_JSON, Document, Error));
        TEST_EXPECT(Document.Buffers.Size() == 2 && Document.Buffers[0].bLoaded && Document.Buffers[0].Data.Size() == 4 && Document.Buffers[0].Data[3] == 3 && !Document.Buffers[1].bLoaded);
        TEST_EXPECT(Document.ExtensionsUsed.Size() == 11 && Document.ExtensionsUsed[5] == TEXT("VENDOR_unknown") && Document.ExtensionsRequired.Size() == 1);
        TEST_EXPECT(Document.Variants.Size() == 2 && Document.Variants[1] == TEXT("Blue") && Document.Scene == 1 && Document.Scenes.Size() == 2 && Document.Scenes[0].Nodes.Size() == 1);
        TEST_EXPECT(Document.Extras.IsObject() && Document.Extras.Find(TEXT("note")) != nullptr);

        TEST_EXPECT(Document.BufferViews.Size() == 2 && Document.BufferViews[1].bMeshopt && Document.BufferViews[1].Meshopt.Count == 2 && Document.BufferViews[1].Meshopt.Filter == TEXT("OCTAHEDRAL"));
        TEST_EXPECT(Document.Images.Size() == 2 && Document.Images[0].Uri == TEXT("base%20colour.png") && Document.Images[1].BufferView == 0 && Document.Images[1].MimeType == TEXT("image/jpeg"));
        TEST_EXPECT(Document.Samplers.Size() == 1 && Document.Samplers[0].WrapS == 33071 && Document.Samplers[0].WrapT == 33648 && Document.Samplers[0].MinFilter == 9987);
        TEST_EXPECT(Document.Textures.Size() == 2 && Document.Textures[0].Sampler == 0 && Document.Textures[1].Source == -1 && Document.Textures[1].BasisuSource == 1);

        TEST_EXPECT(Document.Materials.Size() == 2);
        if (Document.Materials.Size() == 2)
        {
            const FGLTFMaterial& Coated = Document.Materials[0];
            TEST_EXPECT(Coated.BaseColorFactor[3] == 0.75f && Coated.MetallicFactor == 0.2f && Coated.RoughnessFactor == 0.3f && Coated.EmissiveFactor[2] == 3.0f);
            TEST_EXPECT(Coated.BaseColorTexture.Texture == 0 && Coated.BaseColorTexture.TexCoord == 1 && Coated.BaseColorTexture.bHasTransform && Coated.BaseColorTexture.Transform.Rotation == 1.5f);
            TEST_EXPECT(Coated.BaseColorTexture.Transform.Scale[1] == 3.0f && Coated.BaseColorTexture.Transform.Offset[0] == 0.5f && Coated.BaseColorTexture.Transform.TexCoord == 0);
            TEST_EXPECT(Coated.NormalTexture.Scale == 0.5f && Coated.OcclusionTexture.Scale == 0.25f && Coated.AlphaMode == EGLTFAlphaMode::Mask && Coated.AlphaCutoff == 0.3f && Coated.bDoubleSided);
            TEST_EXPECT(Coated.bClearcoat && Coated.ClearcoatFactor == 0.75f && Coated.ClearcoatRoughnessFactor == 0.125f && Coated.ClearcoatNormalTexture.Scale == 2.0f);
            TEST_EXPECT(Coated.bVolume && Coated.ThicknessFactor == 0.5f && Coated.AttenuationDistance == 2.0f && Coated.AttenuationColor[2] == 0.25f);
            TEST_EXPECT(Coated.bSpecular && Coated.SpecularFactor == 0.5f && Coated.SpecularColorFactor[1] == 0.0f && Coated.bSheen && Coated.SheenRoughnessFactor == 0.4f);
            TEST_EXPECT(Coated.bIridescence && Coated.IridescenceThicknessMaximum == 500.0f && Coated.IridescenceIor == 1.3f && Coated.bAnisotropy && Coated.AnisotropyRotation == 0.7f);
            TEST_EXPECT(Coated.bDispersion && Coated.Dispersion == 0.1f && Coated.bDiffuseTransmission && Coated.DiffuseTransmissionFactor == 0.2f && Coated.bEmissiveStrength && Coated.EmissiveStrength == 5.0f);
            TEST_EXPECT(Coated.bIor && Coated.Ior == 1.33f && Coated.bTransmission && Coated.TransmissionFactor == 0.9f && Coated.bUnlit && Coated.bSpecularGlossiness);
            TEST_EXPECT(Coated.DiffuseFactor[3] == 0.4f && Coated.GlossinessFactor == 0.6f && Coated.SpecularGlossinessSpecularFactor[0] == 1.0f && Coated.Extras.Find(TEXT("author")) != nullptr);

            const FGLTFMaterial& Plain = Document.Materials[1];
            TEST_EXPECT(Plain.BaseColorFactor[0] == 1.0f && Plain.MetallicFactor == 1.0f && Plain.AlphaMode == EGLTFAlphaMode::Opaque && Plain.AlphaCutoff == 0.5f && !Plain.bClearcoat && !Plain.bIor);
        }

        TEST_EXPECT(Document.Meshes.Size() == 1 && Document.Meshes[0].Primitives.Size() == 1 && Document.Meshes[0].Weights.Size() == 1);
        if (Document.Meshes.Size() == 1 && Document.Meshes[0].Primitives.Size() == 1)
        {
            const FGLTFPrimitive& Primitive = Document.Meshes[0].Primitives[0];
            TEST_EXPECT(Primitive.FindAttribute(TEXT("POSITION")) == 0 && Primitive.FindAttribute(TEXT("TEXCOORD_1")) == 0 && Primitive.FindAttribute(TEXT("NORMAL")) == -1);
            TEST_EXPECT(Primitive.Mode == EGLTFPrimitiveMode::TriangleStrip && Primitive.Indices == 0 && Primitive.Material == 0 && Primitive.Targets.Size() == 1);
            TEST_EXPECT(Primitive.bDraco && Primitive.Draco.BufferView == 0 && Primitive.Draco.Attributes.Size() == 1 && Primitive.Draco.Attributes[0].Accessor == 3);
            TEST_EXPECT(Primitive.VariantMappings.Size() == 1 && Primitive.VariantMappings[0].Material == 1 && Primitive.VariantMappings[0].Variants[0] == 1);
        }

        TEST_EXPECT(Document.Nodes.Size() == 3);
        if (Document.Nodes.Size() == 3)
        {
            TEST_EXPECT(Document.Nodes[0].bHasMatrix && Document.Nodes[0].Matrix[12] == 5.0f && Document.Nodes[0].Parent == -1 && Document.Nodes[1].Parent == 0 && Document.Nodes[2].Parent == 0);
            TEST_EXPECT(!Document.Nodes[1].bHasMatrix && Document.Nodes[1].Translation[2] == 3.0f && Document.Nodes[1].Rotation[3] == 0.70710678f && Document.Nodes[1].Scale[0] == 2.0f);
            TEST_EXPECT(Document.Nodes[1].Mesh == 0 && Document.Nodes[1].Camera == 1 && Document.Nodes[1].Weights.Size() == 1 && Document.Nodes[2].Light == 0 && Document.Nodes[2].Skin == 0);
            TEST_EXPECT(Document.Nodes[2].bGpuInstancing && Document.Nodes[2].InstancingAttributes.Size() == 1 && Document.Nodes[2].InstancingAttributes[0].Name == TEXT("TRANSLATION"));
        }

        TEST_EXPECT(Document.Lights.Size() == 2 && Document.Lights[0].Type == EGLTFLightType::Spot && Document.Lights[0].OuterConeAngle == 0.5f && Document.Lights[0].Range == 10.0f);
        TEST_EXPECT(Document.Lights.Size() == 2 && Document.Lights[1].Type == EGLTFLightType::Directional && Document.Lights[1].Intensity == 1.0f && Document.Lights[1].Name == TEXT("Sun"));
        TEST_EXPECT(Document.Cameras.Size() == 2 && !Document.Cameras[0].bOrthographic && Document.Cameras[0].YFov == 0.8f && Document.Cameras[0].ZFar == 0.0f && Document.Cameras[0].AspectRatio == 0.0f);
        TEST_EXPECT(Document.Cameras.Size() == 2 && Document.Cameras[1].bOrthographic && Document.Cameras[1].XMag == 2.0f && Document.Cameras[1].ZFar == 50.0f);
        TEST_EXPECT(Document.Skins.Size() == 1 && Document.Skins[0].Joints.Size() == 2 && Document.Skins[0].Skeleton == 0 && Document.Skins[0].InverseBindMatrices == 0);
        TEST_EXPECT(Document.Animations.Size() == 1 && Document.Animations[0].Channels.Size() == 1 && Document.Animations[0].Channels[0].Path == TEXT("rotation") &&
                    Document.Animations[0].Samplers[0].Interpolation == TEXT("STEP"));

        // The file buffer loads from beside it, its name's escape decoded; the meshopt view isn't plain data
        const FString Root = File::MakeAbsolute(TEXT("GLTFTests.Scratch"));
        File::DeleteDirectoryTree(Root);
        File::CreateDirectoryTree(Root);
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Root + TEXT("/far away.bin"));
            const uint8 Far[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
            TEST_EXPECT(Handle && Handle->Write(Far, 8) == 8);
        }

        // Its meshopt view's three bytes aren't a stream, which loading the buffers refuses once they're read
        TEST_EXPECT(!GLTF::LoadBuffers(Document, Root, Error) && Error.Contains(TEXT("buffer view 1 can't be decoded: its attribute header is 0x01")));
        TEST_EXPECT(Document.Buffers[1].bLoaded && Document.Buffers[1].Data[7] == 8);
        TEST_EXPECT(GLTF::GetBufferViewData(Document, 0) != nullptr && GLTF::GetBufferViewData(Document, 1) == nullptr);
        FGLTFDocument Missing;
        TEST_EXPECT(ReadText(SCENE_JSON, Missing, Error) && !GLTF::LoadBuffers(Missing, Root + TEXT("/nowhere"), Error) && Error.Contains(TEXT("buffer 1's file")));
        File::DeleteDirectoryTree(Root);

        TEST_EXPECT(GLTF::DecodeUri(TEXT("a%20b%2Fc.png")) == TEXT("a b/c.png") && GLTF::DecodeUri(TEXT("100%.png")) == TEXT("100%.png"));
        TEST_EXPECT(GLTF::DecodeUri(TEXT("caf%C3%A9.png")) == StringCast<CHAR_T>("caf\xC3\xA9.png").ToString());
    }

    TEST_SECTION(TEXT("A text file may start with a byte order mark"));
    {
        FGLTFDocument Document;
        FString       Error;
        TEST_EXPECT(ReadText("\xEF\xBB\xBF{ \"asset\": { \"version\": \"2.0\" }, \"nodes\": [ { \"name\": \"Marked\" } ] }", Document, Error) && Document.Nodes.Size() == 1);
    }

    TEST_SECTION(TEXT("What isn't glTF 2.0, or names what it doesn't have, is refused naming why"));
    {
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "1.0" } })", TEXT("it's glTF 1.0, and only glTF 2.0 is read")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "nodes": [] })", TEXT("it has no asset version")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "nodes": [ { "mesh": 5 } ] })", TEXT("it names mesh 5 of its 0")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "meshes": [ { "primitives": [] } ], "nodes": [ { "mesh": 1 } ] })", TEXT("it names mesh 1 of its 1")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "nodes": [ { "children": [2] }, { "children": [2] }, {} ] })", TEXT("node 2 has more than one parent")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "nodes": [ { "children": [1] }, { "children": [0] } ] })", TEXT("is its own ancestor")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "buffers": [ { "byteLength": 4 } ] })", TEXT("buffer 0 has no URI")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "buffers": [ { "byteLength": 8, "uri": "data:,abc" } ] })", TEXT("buffer 0's data URI isn't base64")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "buffers": [ { "byteLength": 8, "uri": "data:text/plain,QUJDREVGR0g=" } ] })", TEXT("buffer 0's data URI isn't base64")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "buffers": [ { "byteLength": 4, "uri": "a.bin" } ], "bufferViews": [ { "buffer": 0, "byteOffset": 2, "byteLength": 4 } ] })",
                                    TEXT("isn't one its buffer holds")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "accessors": [ { "componentType": 5124, "count": 1, "type": "SCALAR" } ] })", TEXT("component type 5124")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "meshes": [ { "primitives": [ { "attributes": {}, "mode": 9 } ] } ] })", TEXT("mode is 9")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "nodes": [ )", TEXT("its JSON can't be read")));

        const TArray64<uint8> Version3 = MakeGLB(R"({ "asset": { "version": "2.0" } })", TArray64<uint8>(), 3);
        FGLTFDocument         Document;
        FString               Error;
        TEST_EXPECT(!GLTF::Read(Version3.Data(), Version3.Size(), Document, Error) && Error.Contains(TEXT("its binary header says version 3")));
    }

    TEST_SECTION(TEXT("Counts, offsets and strides that wrap or run past what there is are refused before anything is read, written or given memory for them"));
    {
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "buffers": [ { "byteLength": 4, "uri": "a.bin" } ], "bufferViews": [ { "buffer": 0, "byteOffset": 9223372036854775800, "byteLength": 100 } ] })",
                                    TEXT("isn't one its buffer holds")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "buffers": [ { "byteLength": 4, "uri": "a.bin" } ], "bufferViews": [ { "buffer": 0, "byteOffset": -4, "byteLength": 4 } ] })",
                                    TEXT("isn't one its buffer holds")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "accessors": [ { "componentType": 5126, "count": 4294967299, "type": "SCALAR" } ] })", TEXT("its count is 4294967299")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "samplers": [ { "wrapS": -9223372036854775807 } ] })", TEXT("its wrapS is -9223372036854775807")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "nodes": [ { "children": [0] } ] })", TEXT("node 0 is its own ancestor")));
        TEST_EXPECT(GLTFRefusesWith(R"({ "asset": { "version": "2.0" }, "nodes": [ {}, { "children": [2] }, { "children": [3] }, { "children": [1] } ] })", TEXT("node 1 is its own ancestor")));

        // One buffer of a uint32 1, three floats and a byte of 200, with an accessor, sparse or not, of views over it
        const auto Reads = [](const char* Accessor, bool bIndices, TArray<float>& OutValues, FString& OutError)
        {
            FAnsiString Json = R"({ "asset": { "version": "2.0" }, "buffers": [ { "byteLength": 20, "uri": "data:application/octet-stream;base64,AQAAAAAAgD8AAABAAABAQMgAAAA=" } ],
                "bufferViews": [ { "buffer": 0, "byteLength": 4 }, { "buffer": 0, "byteOffset": 4, "byteLength": 12 }, { "buffer": 0, "byteOffset": 16, "byteLength": 1 } ], "accessors": [ )";
            Json += Accessor;
            Json += " ] }";
            OutError = FString();
            FGLTFDocument  Document;
            TArray<uint32> Indices;
            return ReadText(*Json, Document, OutError) && (bIndices ? GLTF::ReadIndices(Document, 0, Indices, OutError) : GLTF::ReadFloats(Document, 0, 3, OutValues, OutError));
        };

        TArray<float> Values;
        FString       Error;
        TEST_EXPECT(Reads(R"({ "componentType": 5126, "type": "VEC3", "count": 2, "sparse": { "count": 1, "indices": { "bufferView": 0, "componentType": 5125 }, "values": { "bufferView": 1 } } })", false, Values, Error) &&
                    Values.Size() == 6 && Values[2] == 0.0f && Values[3] == 1.0f && Values[5] == 3.0f);

        // 1,431,655,766 elements of three components wrap to two values, and 800,000,000 to fewer than none
        for (const char* Count : { "1431655766", "800000000", "100000000" })
        {
            const FAnsiString Sparse = FAnsiString(R"({ "componentType": 5126, "type": "VEC3", "count": )") + Count + R"(, "sparse": { "count": 1, "indices": { "bufferView": 0, "componentType": 5125 }, "values": { "bufferView": 1 } } })";
            TEST_EXPECT(!Reads(*Sparse, false, Values, Error) && Error.Contains(TEXT("of 3 components, more than are read")));
        }

        TEST_EXPECT(!Reads(R"({ "bufferView": 1, "componentType": 5126, "type": "VEC3", "count": 1431655766 })", false, Values, Error) && Error.Contains(TEXT("of 3 components, more than are read")));
        TEST_EXPECT(!Reads(R"({ "bufferView": 1, "byteOffset": 9223372036854775800, "componentType": 5126, "type": "VEC3", "count": 1 })", false, Values, Error) && Error.Contains(TEXT("accessor 0 runs past its buffer view")));
        TEST_EXPECT(!Reads(R"({ "bufferView": 0, "byteOffset": 9223372036854775800, "componentType": 5125, "type": "SCALAR", "count": 3 })", true, Values, Error) && Error.Contains(TEXT("accessor 0 runs past its buffer view")));
        TEST_EXPECT(!Reads(R"({ "bufferView": 0, "componentType": 5125, "type": "SCALAR", "count": 2 })", true, Values, Error) && Error.Contains(TEXT("accessor 0 runs past its buffer view")));
        for (const char* Sparse : { R"("indices": { "bufferView": 0, "byteOffset": -1000000, "componentType": 5125 }, "values": { "bufferView": 1 })", R"("indices": { "bufferView": 0, "componentType": 5125 }, "values": { "bufferView": 1, "byteOffset": -4 })" })
        {
            const FAnsiString Accessor = FAnsiString(R"({ "componentType": 5126, "type": "VEC3", "count": 3, "sparse": { "count": 1, )") + Sparse + " } }";
            TEST_EXPECT(!Reads(*Accessor, false, Values, Error) && Error.Contains(TEXT("sparse indices or values aren't in buffer views")));
        }

        for (const char* Sparse : { R"("indices": { "bufferView": 0, "byteOffset": 9223372036854775804, "componentType": 5125 }, "values": { "bufferView": 1 })", R"("indices": { "bufferView": 0, "byteOffset": 1, "componentType": 5125 }, "values": { "bufferView": 1 })",
                                    R"("indices": { "bufferView": 0, "componentType": 5125 }, "values": { "bufferView": 1, "byteOffset": 9223372036854775796 })", R"("indices": { "bufferView": 0, "componentType": 5125 }, "values": { "bufferView": 0 })" })
        {
            const FAnsiString Accessor = FAnsiString(R"({ "componentType": 5126, "type": "VEC3", "count": 3, "sparse": { "count": 1, )") + Sparse + " } }";
            TEST_EXPECT(!Reads(*Accessor, false, Values, Error) && Error.Contains(TEXT("accessor 0's sparse values run past their buffer views")));
        }

        TEST_EXPECT(!Reads(R"({ "componentType": 5126, "type": "VEC3", "count": 3, "sparse": { "count": 1, "indices": { "bufferView": 2, "componentType": 5121 }, "values": { "bufferView": 1 } } })", false, Values, Error) &&
                    Error.Contains(TEXT("accessor 0's sparse index 200 is past its 3 elements")));

        // Compressed views of 512 GB, 17 GB and 1 GB in all from a stream of 32 bytes, and ranges and strides their buffers don't have
        const auto Decodes = [](const char* Size, const char* Compression, FString& OutError)
        {
            const FAnsiString Json = FAnsiString(R"({ "asset": { "version": "2.0" }, "buffers": [ { "byteLength": 32, "uri": "data:application/octet-stream;base64,oAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=" }, { "byteLength": )") + Size +
                R"(, "extensions": { "EXT_meshopt_compression": { "fallback": true } } } ], "bufferViews": [ { "buffer": 1, "byteLength": )" + Size + R"(, "extensions": { "EXT_meshopt_compression": { "buffer": 0, )" + Compression + " } } } ] }";
            FGLTFDocument Document;
            OutError = FString();
            return ReadText(*Json, Document, OutError) && GLTF::LoadBuffers(Document, FString(TEXT(".")), OutError);
        };

        TEST_EXPECT(!Decodes("549755748352", R"("byteLength": 32, "byteStride": 256, "count": 2147483392, "mode": "ATTRIBUTES")", Error) && Error.Contains(TEXT("its stream of 32 bytes can't hold 2147483392 elements of 256 bytes")));
        TEST_EXPECT(!Decodes("17179869184", R"("byteLength": 32, "byteStride": 256, "count": 67108864, "mode": "ATTRIBUTES")", Error) && Error.Contains(TEXT("its stream of 32 bytes can't hold")));
        TEST_EXPECT(!Decodes("1200", R"("byteLength": 32, "byteStride": 4, "count": 300, "mode": "TRIANGLES")", Error) && Error.Contains(TEXT("its stream of 32 bytes can't hold 300 elements of 4 bytes")));
        TEST_EXPECT(!Decodes("132", R"("byteLength": 32, "byteStride": 4, "count": 33, "mode": "INDICES")", Error) && Error.Contains(TEXT("its stream of 32 bytes can't hold 33 elements of 4 bytes")));
        TEST_EXPECT(!Decodes("16", R"("byteOffset": 9223372036854775800, "byteLength": 32, "byteStride": 4, "count": 4, "mode": "ATTRIBUTES")", Error) && Error.Contains(TEXT("isn't one its buffers hold")));
        TEST_EXPECT(!Decodes("16", R"("byteOffset": 1, "byteLength": 32, "byteStride": 4, "count": 4, "mode": "ATTRIBUTES")", Error) && Error.Contains(TEXT("isn't one its buffers hold")));
        TEST_EXPECT(!Decodes("16", R"("byteLength": 32, "byteStride": 4, "count": 5, "mode": "ATTRIBUTES")", Error) && Error.Contains(TEXT("isn't one its buffers hold")));
        TEST_EXPECT(!Decodes("16", R"("byteLength": 32, "byteStride": 4, "count": 4, "mode": "POINTS")", Error) && Error.Contains(TEXT("mode POINTS with filter")));

    }

    TEST_SECTION(TEXT("A chain of 200,000 nodes has its parents checked in one pass"));
    {
        static constexpr int32 NUM_NODES = 200000;
        FString Text = TEXT("{ \"asset\": { \"version\": \"2.0\" }, \"nodes\": [ {}");
        Text.Reserve(NUM_NODES * 26);
        for (int32 Index = 1; Index < NUM_NODES; ++Index)
        {
            Text += FString::Printf(TEXT(", { \"children\": [%d] }"), Index - 1);
        }

        Text += TEXT(" ] }");
        const TStringConversion<ANSICHAR, CHAR_T> Json = StringCast<ANSICHAR>(Text);
        FGLTFDocument Document;
        FString       Error;
        TEST_EXPECT(ReadText(Json.Get(), Document, Error) && Document.Nodes.Size() == NUM_NODES && Document.Nodes[0].Parent == 1 && Document.Nodes[NUM_NODES - 1].Parent == -1);
    }

    TEST_SECTION(TEXT("Every meshopt view of Blender's EXT and KHR exports, of each mode and the filters Blender writes, decodes as Blender's own importer decodes it"));
    {
        const FString Folder = Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/GLTF/");
        FJsonValue    Expected;
        TEST_EXPECT(Json::LoadFromFile(Folder + TEXT("meshopt_views.json"), Expected) && Expected.NumMembers() == 2);
        for (int32 File = 0; File < Expected.NumMembers(); ++File)
        {
            TArray64<uint8>         Bytes;
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForRead(Folder + Expected.GetMemberName(File));
            FGLTFDocument           Document;
            FString                 Error;
            const bool bLoaded = Handle && File::ReadFile(Handle.Get(), Bytes) && GLTF::Read(Bytes.Data(), Bytes.Size(), Document, Error) && GLTF::LoadBuffers(Document, Folder, Error);
            TEST_EXPECT(bLoaded);
            if (!bLoaded)
            {
                LOG_ERROR("[GLTFTests]: %s can't be loaded: %s", *Expected.GetMemberName(File), *Error);
            }

            // Blender writes its animation's rotations as quaternions in a view of 16-byte elements, which is read with a warning
            const FJsonValue& Views = Expected.GetMemberValue(File);
            TEST_EXPECT(Views.Num() == 17 && Document.Warnings.Size() == 1 && Document.Warnings[0].Contains(TEXT("a stride of 16")));
            for (int32 Index = 0; Index < Views.Num(); ++Index)
            {
                const FJsonValue& View     = Views[Index];
                const int32       ViewIndex = static_cast<int32>(View.Find(TEXT("view"))->GetInt64Or(-1));
                const FString     Base64    = View.Find(TEXT("decoded"))->GetStringOr(TEXT(""));
                const bool        bQuaternion = View.Find(TEXT("filter"))->GetStringOr(TEXT("")) == TEXT("QUATERNION");
                const TStringConversion<ANSICHAR, CHAR_T> Text = StringCast<ANSICHAR>(Base64);
                TArray64<uint8> Want;
                FBase64Decoder  Decoder;
                Decoder.Decode(reinterpret_cast<const uint8*>(Text.Get()), Text.Length(), Want);

                const uint8* Have   = ViewIndex >= 0 && ViewIndex < Document.BufferViews.Size() ? GLTF::GetBufferViewData(Document, ViewIndex) : nullptr;
                bool         bSame  = Have && Document.BufferViews[ViewIndex].ByteLength == Want.Size();

                // A quaternion's components may differ by one, as the specification allows its filters
                for (int64 Offset = 0; bSame && Offset < Want.Size(); Offset += bQuaternion ? 2 : 1)
                {
                    if (bQuaternion)
                    {
                        int16 A;
                        int16 B;
                        Memory::Memcpy(&A, Have + Offset, 2);
                        Memory::Memcpy(&B, Want.Data() + Offset, 2);
                        bSame = A - B >= -1 && A - B <= 1;
                    }
                    else
                    {
                        bSame = Have[Offset] == Want[Offset];
                    }
                }

                TEST_EXPECT(bSame);
                if (!bSame)
                {
                    LOG_ERROR("[GLTFTests]: %s's view %d (%s, %s) doesn't decode as Blender's importer does", *Expected.GetMemberName(File), ViewIndex,
                              *View.Find(TEXT("mode"))->GetStringOr(TEXT("")), *View.Find(TEXT("filter"))->GetStringOr(TEXT("")));
                }
            }
        }
    }

    TEST_SECTION(TEXT("Streams made here: a version 1 channel of rotated XOR read through literal planes, both index codecs, every filter, and what isn't a stream refused"));
    {
        // Elements 0x12345678 and 0x9abcdef0 from a zero baseline, each the rotation left by 4 of its XOR with the one before
        const uint8 Vertex[] = { 0xA1, 0xFF, 0x81, 0x88, 0x67, 0x88, 0x45, 0x88, 0x23, 0x88, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x42 };
        uint32      Values[2] = {};
        FString     Error;
        TEST_EXPECT(Meshopt::DecodeVertexBuffer(reinterpret_cast<uint8*>(Values), 2, 4, Vertex, sizeof(Vertex), Error) && Values[0] == 0x12345678u && Values[1] == 0x9ABCDEF0u);
        TEST_EXPECT(!Meshopt::DecodeVertexBuffer(reinterpret_cast<uint8*>(Values), 1, 4, Vertex, sizeof(Vertex), Error) && Error.Contains(TEXT("ends 4 bytes before its tail")));
        uint8 Corrupt[sizeof(Vertex)];
        Memory::Memcpy(Corrupt, Vertex, sizeof(Vertex));
        Corrupt[sizeof(Vertex) - 1] = 0x13;
        TEST_EXPECT(!Meshopt::DecodeVertexBuffer(reinterpret_cast<uint8*>(Values), 2, 4, Corrupt, sizeof(Corrupt), Error) && Error.Contains(TEXT("mode byte 0x13")));
        Corrupt[0] = 0xA2;
        TEST_EXPECT(!Meshopt::DecodeVertexBuffer(reinterpret_cast<uint8*>(Values), 2, 4, Corrupt, sizeof(Corrupt), Error) && Error.Contains(TEXT("header is 0xa2")));

        // A sequence of deltas from two baselines: 5, 6, 7, 100 and 4 from the first, then 1000 from the second and 5 from the first
        const uint8 Sequence[] = { 0xD1, 0x14, 0x04, 0x04, 0xF4, 0x02, 0xFE, 0x02, 0xA1, 0x1F, 0x04, 0, 0, 0, 0 };
        uint32      Indices[7] = {};
        TEST_EXPECT(Meshopt::DecodeIndexSequence(reinterpret_cast<uint8*>(Indices), 7, 4, Sequence, sizeof(Sequence), Error));
        TEST_EXPECT(Indices[0] == 5 && Indices[1] == 6 && Indices[2] == 7 && Indices[3] == 100 && Indices[4] == 4 && Indices[5] == 1000 && Indices[6] == 5);
        uint16 Shorts[7] = {};
        TEST_EXPECT(Meshopt::DecodeIndexSequence(reinterpret_cast<uint8*>(Shorts), 7, 2, Sequence, sizeof(Sequence), Error) && Shorts[5] == 1000);
        TEST_EXPECT(!Meshopt::DecodeIndexSequence(reinterpret_cast<uint8*>(Indices), 6, 4, Sequence, sizeof(Sequence), Error) && Error.Contains(TEXT("ends 1 bytes before its tail")));

        // Three new vertices after a reset, (0, 1, 2); the newest edge and a new vertex, (0, 2, 3); the oldest edge, (1, 0), and the second
        // newest vertex, (1, 0, 2); and a reset again, (0, 1, 2). An edge never pushed is refused
        uint8  Triangles[1 + 4 + 2 + 16] = { 0xE1, 0xFE, 0x00, 0x41, 0xFE, 0x00, 0x00 };
        uint32 Corners[12] = {};
        const uint32 Expected[12] = { 0, 1, 2, 0, 2, 3, 1, 0, 2, 0, 1, 2 };
        TEST_EXPECT(Meshopt::DecodeIndexBuffer(reinterpret_cast<uint8*>(Corners), 12, 4, Triangles, sizeof(Triangles), Error) && Memory::Memcmp(Corners, Expected, sizeof(Expected)) == 0);
        Triangles[1] = 0x10;
        TEST_EXPECT(!Meshopt::DecodeIndexBuffer(reinterpret_cast<uint8*>(Corners), 12, 4, Triangles, sizeof(Triangles), Error) && Error.Contains(TEXT("FIFO entry never written")));

        // Octahedral: the pole, and points past the equator folded back, either side; the fourth component kept
        int8 Octahedral[12] = { 0, 0, 127, 5, 100, 100, 127, -3, -100, 100, 127, 7 };
        TEST_EXPECT(Meshopt::ApplyFilter(TEXT("OCTAHEDRAL"), reinterpret_cast<uint8*>(Octahedral), 3, 4, Error));
        TEST_EXPECT(Octahedral[0] == 0 && Octahedral[1] == 0 && Octahedral[2] == 127 && Octahedral[3] == 5 && Octahedral[4] == 42 && Octahedral[5] == 42 && Octahedral[6] == -113 && Octahedral[7] == -3);
        TEST_EXPECT(Octahedral[8] == -42 && Octahedral[9] == 42 && Octahedral[10] == -113 && Octahedral[11] == 7);

        // Quaternion: the identity, its largest component w at index 3
        int16 Quaternion[4] = { 0, 0, 0, static_cast<int16>(32767) };
        TEST_EXPECT(Meshopt::ApplyFilter(TEXT("QUATERNION"), reinterpret_cast<uint8*>(Quaternion), 1, 8, Error));
        TEST_EXPECT(Quaternion[0] == 0 && Quaternion[1] == 0 && Quaternion[2] == 0 && Quaternion[3] == 32767);

        // Exponential: 3 times 2 to the -2, and -5 times 2
        uint32 Exponential[2] = { 0xFE000003u, 0x01FFFFFBu };
        TEST_EXPECT(Meshopt::ApplyFilter(TEXT("EXPONENTIAL"), reinterpret_cast<uint8*>(Exponential), 1, 8, Error));
        float Floats[2];
        Memory::Memcpy(Floats, Exponential, sizeof(Floats));
        TEST_EXPECT(Floats[0] == 0.75f && Floats[1] == -10.0f);

        // Colour: YCoCg of 8 bits, and of 4 bits scaled to 8, one with a negative orange and an alpha of 3 bits widened to 4
        uint8 Color[12] = { 100, 10, 0xFB, 0xFF, 8, 2, 0xFF, 15, 8, 0xFE, 1, 10 };
        TEST_EXPECT(Meshopt::ApplyFilter(TEXT("COLOR"), Color, 3, 4, Error));
        TEST_EXPECT(Color[0] == 115 && Color[1] == 95 && Color[2] == 95 && Color[3] == 255 && Color[4] == 187 && Color[5] == 119 && Color[6] == 119 && Color[7] == 255);
        TEST_EXPECT(Color[8] == 85 && Color[9] == 153 && Color[10] == 153 && Color[11] == 68);
        uint8 Transparent[4] = { 1, 0, 0, 0 };
        TEST_EXPECT(!Meshopt::ApplyFilter(TEXT("COLOR"), Transparent, 1, 4, Error) && Error.Contains(TEXT("alpha is 0")));
        TEST_EXPECT(!Meshopt::ApplyFilter(TEXT("QUATERNION"), Transparent, 1, 4, Error) && Error.Contains(TEXT("doesn't apply to a stride of 4")));
    }

    TEST_END();
}
