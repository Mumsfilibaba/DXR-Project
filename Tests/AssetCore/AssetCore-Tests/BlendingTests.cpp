#include "BlendingTests.h"

#include <AssetCore/AssetImporter.h>
#include <AssetCore/MaterialAsset.h>
#include <AssetCore/ModelAssetFactory.h>
#include <AssetCore/TextureAssetFactory.h>
#include <AssetCore/ModelImporters/FBXImporter.h>
#include <AssetCore/ModelImporters/GLTFImporter.h>
#include <AssetCore/ModelImporters/OBJImporter.h>
#include <AssetCore/ModelImporters/USDImporter.h>
#include <Core/Filesystem/File.h>
#include <Core/Json/Json.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <FormatPNG/PNG.h>

#include "TestCommon/TestMacros.h"
#include "TestCommon/TestMath.h"

#include <cmath>

// The fixtures write_blending_fixtures.py writes with Blender, and blending.json, what Blender's importers read back from each
static FString GetBlendingFixture(const FString& Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/AssetCore/AssetCore-Tests/Fixtures/Blending/") + Name;
}

static const FImportMaterial* FindMaterial(const FImportScene& Scene, const FString& Name)
{
    for (const FImportMaterial& Material : Scene.Materials)
    {
        if (Material.Name == Name)
        {
            return &Material;
        }
    }

    return nullptr;
}

// Blender's alpha, transmission and index of refraction against the material's, and whether a texture drives its opacity
static bool MatchesBlender(const FImportMaterial& Material, const FJsonValue& Want, FString& OutDifference)
{
    const FMaterialSourceRoute& Route     = Material.Routes[EMaterialScalar::Opacity];
    const bool                  bTextured = Material.bAlphaBlend && Route.IsRouted() && Material.Textures[Route.Texture] >= 0 && Route.Texture != EMaterialTexture::Transmission;
    const float                 Alpha     = Material.bAlphaBlend ? Material.Opacity : 1.0f;
    const double                Expected[3] = { Want.Find(TEXT("alpha"))->GetDoubleOr(-1.0), Want.Find(TEXT("transmission"))->GetDoubleOr(-1.0), Want.Find(TEXT("ior"))->GetDoubleOr(-1.0) };
    const float                 Have[3]     = { Alpha, Material.Transmission, Material.IndexOfRefraction };
    for (int32 Index = 0; Index < 3; ++Index)
    {
        if (!TestMath::IsNear(Have[Index], Expected[Index], 2.0e-3))
        {
            OutDifference = FString::Printf(TEXT("'%s' has %f where Blender reads %f (alpha, transmission, IOR: %d)"), *Material.Name, Have[Index], Expected[Index], Index);
            return false;
        }
    }

    if (bTextured != Want.Find(TEXT("alpha_textured"))->GetBoolOr(!bTextured))
    {
        OutDifference = FString::Printf(TEXT("'%s' %s a texture for its alpha where Blender reads the opposite"), *Material.Name, bTextured ? TEXT("has") : TEXT("lacks"));
        return false;
    }

    return true;
}

// An 8 x 8 RGBA picture whose alpha GetAlpha(X, Y) gives
template<typename GetAlphaType>
static bool WriteAlphaPng(const FString& Filename, const GetAlphaType& GetAlpha)
{
    TArray<uint8> Pixels;
    for (int32 Y = 0; Y < 8; ++Y)
    {
        for (int32 X = 0; X < 8; ++X)
        {
            Pixels.Append({ 40, 160, 40, GetAlpha(X, Y) });
        }
    }

    FString Error;
    return PNG::WriteFile(Filename, FImageView(Pixels.Data(), 8, 8), Error);
}

bool Blending_Test()
{
    TEST_BEGIN();

    FJsonValue Readings;
    TEST_EXPECT(Json::LoadFromFile(GetBlendingFixture(TEXT("blending.json")), Readings) && Readings.Find(TEXT("files")));
    if (!Readings.Find(TEXT("files")))
    {
        TEST_END();
    }

    TEST_SECTION(TEXT("Each importer reads the alpha, transmission and index of refraction Blender wrote as Blender reads them, and whether a texture drives the alpha"));
    {
        FOBJImporter      OBJ;
        FFBXImporter      FBX;
        FGLTFImporter     GLTF;
        FUSDImporter      USD;
        IModelImporter*   Importers[] = { &OBJ, &FBX, &GLTF, &USD };
        const FJsonValue& Files       = *Readings.Find(TEXT("files"));
        TEST_EXPECT(Files.Num() == 4);
        for (int32 Index = 0; Index < Files.Num() && Index < 4; ++Index)
        {
            const FString File = Files[Index].Find(TEXT("file"))->GetStringOr(TEXT(""));
            FImportScene  Scene;
            FString       Error;
            TEST_EXPECT(Importers[Index]->ImportFromFile(FStringView(GetBlendingFixture(File)), EMeshImportFlags::Default, Scene, Error));

            const FJsonValue& Materials = *Files[Index].Find(TEXT("materials"));
            for (const CHAR_T* Name : { TEXT("Veil"), TEXT("Glass"), TEXT("Leaf"), TEXT("Smoke") })
            {
                const FImportMaterial* Material = FindMaterial(Scene, Name);
                FString                Difference;
                const bool bMatches = Material && Materials.Find(Name) && MatchesBlender(*Material, *Materials.Find(Name), Difference);
                TEST_EXPECT(bMatches);
                if (!bMatches)
                {
                    LOG_ERROR("%s: %s", *File, Material ? *Difference : TEXT("no such material"));
                }
            }
        }
    }

    TEST_SECTION(TEXT("FBX's alpha as Blender reads it: 1 - TransparencyFactor, or Opacity where that's 0 or 1, as 3ds Max writes it"));
    {
        // Two quads written here as text, one material with TransparencyFactor alone and one with Opacity alone under a factor of 0
        const FString Root = File::MakeAbsolute(TEXT("BlendingTests.Scratch"));
        File::CreateDirectoryTree(Root);
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Root + TEXT("/alpha.fbx"));
            TEST_EXPECT(Handle && File::WriteTextFile(Handle.Get(), FString(TEXT("; FBX 7.4.0 project file\nObjects:  {\n")
                TEXT("\tGeometry: 10, \"Geometry::Quad\", \"Mesh\" {\n\t\tVertices: *12 {\n\t\t\ta: 0,0,0,1,0,0,1,1,0,0,1,0\n\t\t}\n")
                TEXT("\t\tPolygonVertexIndex: *4 {\n\t\t\ta: 0,1,2,-4\n\t\t}\n\t}\n")
                TEXT("\tModel: 20, \"Model::Factor\", \"Mesh\" {\n\t}\n\tModel: 21, \"Model::Max\", \"Mesh\" {\n\t}\n")
                TEXT("\tMaterial: 30, \"Material::Factor\", \"\" {\n\t\tProperties70:  {\n\t\t\tP: \"TransparencyFactor\", \"Number\", \"\", \"A\",0.25\n\t\t}\n\t}\n")
                TEXT("\tMaterial: 31, \"Material::Max\", \"\" {\n\t\tProperties70:  {\n\t\t\tP: \"TransparentColor\", \"Color\", \"\", \"A\",1,1,1\n")
                TEXT("\t\t\tP: \"TransparencyFactor\", \"Number\", \"\", \"A\",0\n\t\t\tP: \"Opacity\", \"Number\", \"\", \"A\",0.6\n\t\t}\n\t}\n}\n")
                TEXT("Connections:  {\n\tC: \"OO\",20,0\n\tC: \"OO\",21,0\n\tC: \"OO\",10,20\n\tC: \"OO\",10,21\n\tC: \"OO\",30,20\n\tC: \"OO\",31,21\n}\n"))));
        }

        FFBXImporter Importer;
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(Importer.ImportFromFile(FStringView(Root + TEXT("/alpha.fbx")), EMeshImportFlags::None, Scene, Error));
        const FImportMaterial* Factor = FindMaterial(Scene, TEXT("Factor"));
        const FImportMaterial* Max    = FindMaterial(Scene, TEXT("Max"));
        TEST_EXPECT(Factor && Max && Factor->bAlphaBlend && std::fabs(Factor->Opacity - 0.75f) < 1.0e-4f && Max->bAlphaBlend && std::fabs(Max->Opacity - 0.6f) < 1.0e-4f);
        File::DeleteDirectoryTree(Root);
    }

    TEST_SECTION(TEXT("Imported as assets under the Auto blend mode, a clean cut-out is a mask, a soft one and a constant alpha blend, and transmission refracts"));
    {
        const FString Scratch = File::MakeAbsolute(TEXT("BlendingTests.Scratch"));
        const FString Content = Scratch + TEXT("/Content");
        File::DeleteDirectoryTree(Scratch);
        TEST_EXPECT(File::CreateDirectoryTree(Content));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));

        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        for (const CHAR_T* Source : { TEXT("blending.glb"), TEXT("blending.obj") })
        {
            const FString            Folder = FString(TEXT("/Project/")) + File::ExtractExtension(FString(Source));
            const FAssetImportResult Result = Importer.ImportFile(GetBlendingFixture(Source), Folder);
            TEST_EXPECT(Result.Error == EAssetImportError::None);

            const FString      Materials = Content + TEXT("/") + File::ExtractExtension(FString(Source)) + TEXT("/Materials/");
            FMaterialAssetData Leaf;
            FMaterialAssetData Smoke;
            FMaterialAssetData Veil;
            FString            Error;
            TEST_EXPECT(MaterialAssets::LoadFromFile(Materials + TEXT("Leaf.dxrmaterial"), Leaf, Error));
            TEST_EXPECT(MaterialAssets::LoadFromFile(Materials + TEXT("Smoke.dxrmaterial"), Smoke, Error));
            TEST_EXPECT(MaterialAssets::LoadFromFile(Materials + TEXT("Veil.dxrmaterial"), Veil, Error));
            TEST_EXPECT(IsEnumFlagSet(Leaf.Info.MaterialFlags, EMaterialFlags::EnableAlpha) && !IsEnumFlagSet(Leaf.Info.MaterialFlags, EMaterialFlags::Translucent));
            TEST_EXPECT(IsEnumFlagSet(Smoke.Info.MaterialFlags, EMaterialFlags::Translucent) && !IsEnumFlagSet(Smoke.Info.MaterialFlags, EMaterialFlags::EnableAlpha));
            TEST_EXPECT(IsEnumFlagSet(Veil.Info.MaterialFlags, EMaterialFlags::Translucent) && std::fabs(Veil.Info.Opacity - 0.5f) < 1.0e-3f);

            // Only glTF keeps the glass's transmission: everything through, refracted at 1.45
            FMaterialAssetData Glass;
            TEST_EXPECT(MaterialAssets::LoadFromFile(Materials + TEXT("Glass.dxrmaterial"), Glass, Error));
            const bool bRefracts = IsEnumFlagSet(Glass.Info.MaterialFlags, EMaterialFlags::Translucent) && IsEnumFlagSet(Glass.Info.MaterialFlags, EMaterialFlags::EnableRefraction);
            TEST_EXPECT(FString(Source).EndsWith(TEXT(".glb")) ? bRefracts && Glass.Info.Opacity < 1.0e-3f && std::fabs(Glass.Info.IndexOfRefraction - 1.45f) < 1.0e-3f : !bRefracts);
        }

        // A clean cut-out at a factor below 1 blends, as the factor fades it where a mask would cut it
        TEST_EXPECT(File::CreateDirectoryTree(Scratch + TEXT("/Faded")));
        TArray<uint8> Leaf;
        {
            TFileRef<IPlatformFile> Fixture = FPlatformFile::OpenForRead(GetBlendingFixture(TEXT("leaf.png")));
            TEST_EXPECT(Fixture && File::ReadFile(Fixture.Get(), Leaf));
        }
        {
            TFileRef<IPlatformFile> Image = FPlatformFile::OpenForWrite(Scratch + TEXT("/Faded/leaf.png"));
            TEST_EXPECT(Image && Image->Write(Leaf.Data(), static_cast<uint32>(Leaf.Size())) == Leaf.Size());
            TFileRef<IPlatformFile> Model = FPlatformFile::OpenForWrite(Scratch + TEXT("/Faded/faded.obj"));
            TEST_EXPECT(Model && File::WriteTextFile(Model.Get(), FString(TEXT("mtllib faded.mtl\nv 0 0 0\nv 1 0 0\nv 1 1 0\nvt 0 0\nvt 1 0\nvt 1 1\nusemtl Faded\nf 1/1 2/2 3/3\n"))));
            TFileRef<IPlatformFile> Library = FPlatformFile::OpenForWrite(Scratch + TEXT("/Faded/faded.mtl"));
            TEST_EXPECT(Library && File::WriteTextFile(Library.Get(), FString(TEXT("newmtl Faded\nd 0.5\nmap_Kd leaf.png\nmap_d leaf.png\n"))));
        }

        TEST_EXPECT(Importer.ImportFile(Scratch + TEXT("/Faded/faded.obj"), TEXT("/Project/Faded")).Error == EAssetImportError::None);
        FMaterialAssetData Faded;
        FString            Error;
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Faded/Materials/Faded.dxrmaterial"), Faded, Error));
        TEST_EXPECT(IsEnumFlagSet(Faded.Info.MaterialFlags, EMaterialFlags::Translucent) && std::fabs(Faded.Info.Opacity - 0.5f) < 1.0e-3f);

        File::DeleteDirectoryTree(Scratch);
    }

    TEST_SECTION(TEXT("An FBX material declaring no transparency blends with its base colour's alpha when enough of it is clear: a clean cut-out masks, double-sided, a soft one blends, an opaque one or one barely clear stays opaque, and the setting can say no (3.23c)"));
    {
        const FString Scratch = File::MakeAbsolute(TEXT("BlendingTests.Scratch"));
        const FString Content = Scratch + TEXT("/Content");
        const FString Source  = Scratch + TEXT("/Source");
        File::DeleteDirectoryTree(Scratch);
        TEST_EXPECT(File::CreateDirectoryTree(Content) && File::CreateDirectoryTree(Source));

        // A clean cut-out is half clear, a soft one ramps through partial alpha, an opaque one has nothing clear
        TEST_EXPECT(WriteAlphaPng(Source + TEXT("/cutout.png"), [](int32 X, int32) { return static_cast<uint8>(X < 4 ? 255 : 0); }));
        TEST_EXPECT(WriteAlphaPng(Source + TEXT("/opaque.png"), [](int32, int32) { return static_cast<uint8>(255); }));
        TEST_EXPECT(WriteAlphaPng(Source + TEXT("/soft.png"), [](int32 X, int32 Y) { return static_cast<uint8>(40 + X * 20 + Y * 4); }));
        {
            TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Source + TEXT("/foliage.fbx"));
            FString Text = TEXT("; FBX 7.4.0 project file\nObjects:  {\n\tGeometry: 10, \"Geometry::Quad\", \"Mesh\" {\n\t\tVertices: *12 {\n\t\t\ta: 0,0,0,1,0,0,1,1,0,0,1,0\n\t\t}\n")
                TEXT("\t\tPolygonVertexIndex: *4 {\n\t\t\ta: 0,1,2,-4\n\t\t}\n\t}\n");
            const CHAR_T* Names[3] = { TEXT("Leaf"), TEXT("Bark"), TEXT("Haze") };
            for (int32 Index = 0; Index < 3; ++Index)
            {
                Text += FString::Printf(TEXT("\tModel: %d, \"Model::%s\", \"Mesh\" {\n\t}\n\tMaterial: %d, \"Material::%s\", \"\" {\n\t\tShadingModel: \"phong\"\n\t}\n"), 20 + Index, Names[Index], 30 + Index, Names[Index]);
            }

            // Veil declares its transparency through the leaf's own texture, which is then measured whatever the setting says
            Text += TEXT("\tModel: 23, \"Model::Veil\", \"Mesh\" {\n\t}\n\tMaterial: 33, \"Material::Veil\", \"\" {\n\t\tShadingModel: \"phong\"\n\t\tProperties70:  {\n")
                    TEXT("\t\t\tP: \"TransparencyFactor\", \"Number\", \"\", \"A\",0.5\n\t\t}\n\t}\n");
            Text += TEXT("\tTexture: 40, \"Texture::Cutout\", \"\" {\n\t\tRelativeFilename: \"cutout.png\"\n\t}\n\tTexture: 41, \"Texture::Opaque\", \"\" {\n\t\tRelativeFilename: \"opaque.png\"\n\t}\n")
                    TEXT("\tTexture: 42, \"Texture::Soft\", \"\" {\n\t\tRelativeFilename: \"soft.png\"\n\t}\n}\nConnections:  {\n");
            for (int32 Index = 0; Index < 3; ++Index)
            {
                Text += FString::Printf(TEXT("\tC: \"OO\",%d,0\n\tC: \"OO\",10,%d\n\tC: \"OO\",%d,%d\n\tC: \"OP\",%d,%d, \"DiffuseColor\"\n"), 20 + Index, 20 + Index, 30 + Index, 20 + Index, 40 + Index, 30 + Index);
            }

            Text += TEXT("\tC: \"OO\",23,0\n\tC: \"OO\",10,23\n\tC: \"OO\",33,23\n\tC: \"OP\",40,33, \"DiffuseColor\"\n}\n");
            TEST_EXPECT(Handle && File::WriteTextFile(Handle.Get(), Text));
        }

        FFBXImporter FBX;
        FImportScene Scene;
        FString      Error;
        TEST_EXPECT(FBX.ImportFromFile(FStringView(Source + TEXT("/foliage.fbx")), EMeshImportFlags::Default, Scene, Error) && Scene.Materials.Size() == 4);
        for (const FImportMaterial& Material : Scene.Materials)
        {
            const bool bVeil = Material.Name == TEXT("Veil");
            TEST_EXPECT(Material.bAlphaFromBaseColor == !bVeil && Material.bAlphaBlend == bVeil);
        }

        // Blender declares its alpha whenever it has one, so its materials are never guessed at
        FImportScene Blender;
        TEST_EXPECT(FBX.ImportFromFile(FStringView(Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/FBX/blender_pbr.fbx")), EMeshImportFlags::Default, Blender, Error));
        TEST_EXPECT(!Blender.Materials.IsEmpty() && !Blender.Materials.ContainsWithPredicate([](const FImportMaterial& Material) { return Material.bAlphaFromBaseColor; }));

        FContentMounts Mounts;
        TEST_EXPECT(Mounts.Mount(FContentMounts::ProjectRoot, Content));
        TSharedPtr<FTextureAssetFactory> TextureFactory = MakeSharedPtr<FTextureAssetFactory>();
        FAssetImporter Importer(Mounts);
        Importer.RegisterFactory(TextureFactory);
        Importer.RegisterFactory(MakeSharedPtr<FModelAssetFactory>(TextureFactory));
        for (const bool bAllowed : { true, false })
        {
            FAssetImportOptions Options;
            Options.Settings = FJsonValue::MakeObject();
            Options.Settings.AddMember(TEXT("AlphaFromBaseColor"), FJsonValue(bAllowed));
            const FString Folder = bAllowed ? TEXT("Allowed") : TEXT("Refused");
            TEST_EXPECT(Importer.ImportFile(Source + TEXT("/foliage.fbx"), FString(TEXT("/Project/")) + Folder, Options).Error == EAssetImportError::None);

            FMaterialAssetData Leaf;
            FMaterialAssetData Bark;
            FMaterialAssetData Haze;
            const FString      Materials = Content + TEXT("/") + Folder + TEXT("/Materials/");
            TEST_EXPECT(MaterialAssets::LoadFromFile(Materials + TEXT("Leaf.dxrmaterial"), Leaf, Error) && MaterialAssets::LoadFromFile(Materials + TEXT("Bark.dxrmaterial"), Bark, Error) &&
                MaterialAssets::LoadFromFile(Materials + TEXT("Haze.dxrmaterial"), Haze, Error));
            const EMaterialFlags Alpha = EMaterialFlags::EnableAlpha | EMaterialFlags::Translucent | EMaterialFlags::DoubleSided;
            if (bAllowed)
            {
                TEST_EXPECT(IsEnumFlagSet(Leaf.Info.MaterialFlags, EMaterialFlags::EnableAlpha) && IsEnumFlagSet(Leaf.Info.MaterialFlags, EMaterialFlags::DoubleSided) && !IsEnumFlagSet(Leaf.Info.MaterialFlags, EMaterialFlags::Translucent));
                TEST_EXPECT(IsEnumFlagSet(Haze.Info.MaterialFlags, EMaterialFlags::Translucent) && IsEnumFlagSet(Haze.Info.MaterialFlags, EMaterialFlags::DoubleSided) && !IsEnumFlagSet(Haze.Info.MaterialFlags, EMaterialFlags::EnableAlpha));
            }
            else
            {
                TEST_EXPECT((Leaf.Info.MaterialFlags & Alpha) == EMaterialFlags::None && (Haze.Info.MaterialFlags & Alpha) == EMaterialFlags::None);
            }

            TEST_EXPECT((Bark.Info.MaterialFlags & Alpha) == EMaterialFlags::None);
        }

        // Imported again beside it, it uses the textures already built and what they measured of each channel, and blends alike
        const FAssetImportResult Again = Importer.ImportFile(Source + TEXT("/foliage.fbx"), TEXT("/Project/Again"));
        TEST_EXPECT(Again.Error == EAssetImportError::None && !Again.WrittenAssets.ContainsWithPredicate([](const FString& Path) { return Path.Contains(TEXT("/Textures/")); }));
        for (const CHAR_T* Name : { TEXT("Leaf"), TEXT("Bark"), TEXT("Haze"), TEXT("Veil") })
        {
            FMaterialAssetData First;
            FMaterialAssetData Second;
            TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Allowed/Materials/") + Name + TEXT(".dxrmaterial"), First, Error));
            TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Again/Materials/") + Name + TEXT(".dxrmaterial"), Second, Error) && First.Info.MaterialFlags == Second.Info.MaterialFlags);
        }

        // One clear texel in a 32 x 32 picture is under 0.5%, too few to count
        TArray<uint8> BarelyClear;
        for (int32 Index = 0; Index < 32 * 32; ++Index)
        {
            BarelyClear.Append({ static_cast<uint8>(Index == 0 ? 200 : 90), 70, 50, static_cast<uint8>(Index == 0 ? 0 : 255) });
        }

        FMaterialAssetData Sparse;
        TEST_EXPECT(PNG::WriteFile(Source + TEXT("/cutout.png"), FImageView(BarelyClear.Data(), 32, 32), Error) && PNG::WriteFile(Source + TEXT("/opaque.png"), FImageView(BarelyClear.Data(), 32, 32), Error));
        TEST_EXPECT(Importer.ImportFile(Source + TEXT("/foliage.fbx"), TEXT("/Project/Barely")).Error == EAssetImportError::None);
        TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/Barely/Materials/Leaf.dxrmaterial"), Sparse, Error));
        TEST_EXPECT((Sparse.Info.MaterialFlags & (EMaterialFlags::EnableAlpha | EMaterialFlags::Translucent | EMaterialFlags::DoubleSided)) == EMaterialFlags::None);

        // Shown opaque, each keeps the colour its clear texel has rather than its neighbours': the one another material reads its transparency
        // from too, and the one no material does
        for (const CHAR_T* Name : { TEXT("cutout"), TEXT("opaque") })
        {
            FAssetFileReader  Reader;
            TArray64<uint8>   Payload;
            FTextureAssetData Picture;
            TEST_EXPECT(Reader.Open(Content + TEXT("/Barely/Textures/") + Name + TEXT(".dxrasset"), Error) && Reader.ReadChunk(AssetChunk::Data, Payload, Error) && TextureAssets::Read(Payload, Picture, Error));
            TEST_EXPECT(!Picture.Mips.IsEmpty() && Picture.Mips[0].Data.Size() == BarelyClear.Size() && Memory::Memcmp(Picture.Mips[0].Data.Data(), BarelyClear.Data(), BarelyClear.Size()) == 0);
        }

        // Two materials reading their opacity from two channels of one picture, each by its own: red is a clean cut-out, green a ramp
        TArray<uint8> Packed;
        for (int32 Index = 0; Index < 32 * 32; ++Index)
        {
            Packed.Append({ static_cast<uint8>(Index % 32 < 16 ? 255 : 0), static_cast<uint8>((Index % 32) * 8), 0, 255 });
        }

        for (const bool bCleanFirst : { true, false })
        {
            const auto Write = [&Source](const CHAR_T* Name, const FString& Text)
            {
                TFileRef<IPlatformFile> Handle = FPlatformFile::OpenForWrite(Source + Name);
                return Handle && File::WriteTextFile(Handle.Get(), Text);
            };

            const FString Folder = bCleanFirst ? TEXT("CleanFirst") : TEXT("SoftFirst");
            TEST_EXPECT(PNG::WriteFile(Source + TEXT("/packed.png"), FImageView(Packed.Data(), 32, 32), Error));
            TEST_EXPECT(Write(TEXT("/packed.mtl"), FString::Printf(TEXT("newmtl One\nmap_d -imfchan %c packed.png\nnewmtl Two\nmap_d -imfchan %c packed.png\n"), bCleanFirst ? 'r' : 'g', bCleanFirst ? 'g' : 'r')));
            TEST_EXPECT(Write(TEXT("/packed.obj"), TEXT("mtllib packed.mtl\nv 0 0 0\nv 1 0 0\nv 1 1 0\nvt 0 0\nvt 1 0\nvt 1 1\nusemtl One\nf 1/1 2/2 3/3\nusemtl Two\nf 3/3 2/2 1/1\n")));

            FMaterialAssetData One;
            FMaterialAssetData Two;
            TEST_EXPECT(Importer.ImportFile(Source + TEXT("/packed.obj"), FString(TEXT("/Project/")) + Folder).Error == EAssetImportError::None);
            TEST_EXPECT(MaterialAssets::LoadFromFile(Content + TEXT("/") + Folder + TEXT("/Materials/One.dxrmaterial"), One, Error) &&
                MaterialAssets::LoadFromFile(Content + TEXT("/") + Folder + TEXT("/Materials/Two.dxrmaterial"), Two, Error));
            const FMaterialAssetData& Clean = bCleanFirst ? One : Two;
            const FMaterialAssetData& Ramp  = bCleanFirst ? Two : One;
            TEST_EXPECT(IsEnumFlagSet(Clean.Info.MaterialFlags, EMaterialFlags::EnableAlpha) && !IsEnumFlagSet(Clean.Info.MaterialFlags, EMaterialFlags::Translucent));
            TEST_EXPECT(IsEnumFlagSet(Ramp.Info.MaterialFlags, EMaterialFlags::Translucent) && !IsEnumFlagSet(Ramp.Info.MaterialFlags, EMaterialFlags::EnableAlpha));
        }

        File::DeleteDirectoryTree(Scratch);
    }

    TEST_END();
}
