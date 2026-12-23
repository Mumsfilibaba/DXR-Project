#include "RoundTripTests.h"

#include <AssetCore/AssetFile.h>
#include <AssetCore/AssetImporter.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/MeshAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>

#include "TestCommon/TestMacros.h"

#include <cmath>

// roundtrip.glb, which write_roundtrip_fixture.py writes with Blender, and roundtrip.json, what Blender's importer reads back from it
static FString GetRoundTripFixture(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/RoundTrip/") + Name;
}

static bool IsNear(double Value, double Expected)
{
    return std::fabs(Value - Expected) < 1.0e-3 * (1.0 + std::fabs(Expected));
}

bool RoundTrip_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A glTF with COLOR_0, emission and transmission round-trips through the assets with what Blender reads from it"));
    {
        FJsonValue Reading;
        TEST_EXPECT(Json::LoadFromFile(GetRoundTripFixture(TEXT("roundtrip.json")), Reading) && Reading.Find(TEXT("colours")));

        const FString Scratch = File::MakeAbsolute(TEXT("RoundTripTests.Scratch"));
        File::DeleteDirectoryTree(Scratch);
        TEST_EXPECT(File::CreateDirectoryTree(Scratch + TEXT("/Content")));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Scratch + TEXT("/Content")));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        TEST_EXPECT(Importer.ImportFile(GetRoundTripFixture(TEXT("roundtrip.glb")), TEXT("/Project/RoundTrip")).Error == EAssetImportError::None);

        // The mesh's colour stream holds Blender's colours, encoded as the stream holds them
        FAssetFileReader Reader;
        TArray64<uint8>  Payload;
        FMeshAssetData   Mesh;
        FString          Error;
        TEST_CHECK(Reader.Open(Scratch + TEXT("/Content/RoundTrip/Meshes/Panel.dxrasset"), Error) && Reader.ReadChunk(AssetChunk::Data, Payload, Error) && MeshAssets::Read(Payload, Mesh, Error));
        const TArray64<uint8>& Stream = Mesh.Mesh.PackedStreams[EMeshStream::Color];
        TArray<uint32>       Colors;
        for (int32 Vertex = 0; Mesh.Mesh.HasVertexColors() && Vertex * 4 + 3 < Stream.Size(); ++Vertex)
        {
            Colors.AddUnique(static_cast<uint32>(Stream[Vertex * 4]) | (static_cast<uint32>(Stream[Vertex * 4 + 1]) << 8) | (static_cast<uint32>(Stream[Vertex * 4 + 2]) << 16) |
                             (static_cast<uint32>(Stream[Vertex * 4 + 3]) << 24));
        }

        const FJsonValue* Wanted = Reading.Find(TEXT("colours"));
        bool bColours = Wanted && Colors.Size() == Wanted->Num();
        for (int32 Index = 0; bColours && Index < Wanted->Num(); ++Index)
        {
            const FJsonValue& Want    = (*Wanted)[Index];
            const uint32      Encoded = FSourceVertex::MakeColor(static_cast<float>(Want[0].GetDoubleOr(0.0)), static_cast<float>(Want[1].GetDoubleOr(0.0)),
                                                                 static_cast<float>(Want[2].GetDoubleOr(0.0)), static_cast<float>(Want[3].GetDoubleOr(0.0))).ToPackedRGBA();
            bool bFound = false;
            for (uint32 Have : Colors)
            {
                bool bNear = true;
                for (int32 Channel = 0; Channel < 4; ++Channel)
                {
                    const int32 Difference = static_cast<int32>((Have >> (Channel * 8)) & 0xFF) - static_cast<int32>((Encoded >> (Channel * 8)) & 0xFF);
                    bNear = bNear && Difference >= -1 && Difference <= 1;
                }

                bFound = bFound || bNear;
            }

            bColours = bFound;
        }

        TEST_EXPECT(bColours);

        // The material multiplies by them, emits Blender's colour times strength, and passes half the light through refracted at 1.33
        FMaterialAssetData Lamp;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Scratch + TEXT("/Content/RoundTrip/Materials/Lamp.dxrmaterial"), Lamp, Error));
        TEST_CHECK(Reading.Find(TEXT("emission")) && Reading.Find(TEXT("emission"))->Num() >= 3 && Reading.Find(TEXT("transmission")) && Reading.Find(TEXT("ior")));
        const FJsonValue& Emission = *Reading.Find(TEXT("emission"));
        TEST_EXPECT(Lamp.bMultiplyVertexColor);
        TEST_EXPECT(IsNear(Lamp.EmissiveColor.R * Lamp.EmissiveIntensity, Emission[0].GetDoubleOr(0.0)) && IsNear(Lamp.EmissiveColor.G * Lamp.EmissiveIntensity, Emission[1].GetDoubleOr(0.0)) &&
                    IsNear(Lamp.EmissiveColor.B * Lamp.EmissiveIntensity, Emission[2].GetDoubleOr(0.0)));
        TEST_EXPECT(IsEnumFlagSet(Lamp.Info.MaterialFlags, EMaterialFlags::Translucent) && IsEnumFlagSet(Lamp.Info.MaterialFlags, EMaterialFlags::EnableRefraction));
        TEST_EXPECT(IsNear(1.0 - Lamp.Info.Opacity, Reading.Find(TEXT("transmission"))->GetDoubleOr(0.0)) && IsNear(Lamp.Info.IndexOfRefraction, Reading.Find(TEXT("ior"))->GetDoubleOr(0.0)));
        Reader.Close();
        TEST_EXPECT(File::DeleteDirectoryTree(Scratch));
    }

    TEST_END();
}
