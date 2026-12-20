#include "Core/Memory/Memory.h"
#include "SourceFormats/FBXScene.h"

// Materials, textures and videos as the FBX SDK writes them: a material's properties, with the textures connected to them by "OP"
// connections; a texture's file names and UV transform, its Video below it, and the image the video may embed, raw in a binary file and
// in base64 in an ASCII one; and a layered texture's layers in connection order with their blend modes and alphas

static int32 DecodeBase64Character(CHAR_T Character)
{
    if (Character >= 'A' && Character <= 'Z')
    {
        return Character - 'A';
    }

    if (Character >= 'a' && Character <= 'z')
    {
        return Character - 'a' + 26;
    }

    if (Character >= '0' && Character <= '9')
    {
        return Character - '0' + 52;
    }

    return Character == '+' ? 62 : Character == '/' ? 63 : -1;
}

void FFBXScene::GetTextureLinks(int32 Object, TArray<FFBXTextureLink>& OutLinks) const
{
    OutLinks.Clear();
    for (int32 Connection : Objects[Object].ChildConnections)
    {
        const FFBXConnection& Link  = Connections[Connection];
        const FString&        Class = Objects[Link.Child].Class;
        if (!Link.ParentProperty.IsEmpty() && (Class == TEXT("Texture") || Class == TEXT("LayeredTexture") || Class == TEXT("ProceduralTexture")))
        {
            FFBXTextureLink& Entry = OutLinks.Emplace();
            Entry.Texture  = Link.Child;
            Entry.Property = Link.ParentProperty;
        }
    }
}

void FFBXScene::GetCompoundProperties(const FFBXObject& Object, const FString& Compound, TArray<const FFBXPropertyValue*>& OutProperties) const
{
    OutProperties.Clear();
    const FString Prefix = Compound + TEXT("|");
    const auto Collect = [&OutProperties, &Prefix, this, &Object](const TArray<FFBXPropertyValue>& Properties)
    {
        for (const FFBXPropertyValue& Property : Properties)
        {
            if (Property.Name.StartsWith(*Prefix) && FindProperty(Object, *Property.Name) == &Property)
            {
                OutProperties.Add(&Property);
            }
        }
    };

    Collect(Object.Properties);
    if (Object.Template >= 0)
    {
        Collect(Templates[Object.Template].Properties);
    }
}

FString FFBXScene::GetShadingModel(int32 Material) const
{
    FString Model = ReadText(Objects[Material].Node, TEXT("ShadingModel"), 0);
    Model.ToLowerInline();
    return Model;
}

FFBXTexture FFBXScene::ReadTexture(int32 Texture) const
{
    const FFBXObject& Object = Objects[Texture];
    FFBXTexture Result;
    Result.FileName         = ReadText(Object.Node, TEXT("FileName"), 0);
    Result.FileName         = Result.FileName.IsEmpty() ? ReadText(Object.Node, TEXT("Filename"), 0) : Result.FileName;
    Result.RelativeFileName = ReadText(Object.Node, TEXT("RelativeFilename"), 0);
    Result.Media            = ReadText(Object.Node, TEXT("Media"), 0);
    Result.TextureName      = ReadText(Object.Node, TEXT("TextureName"), 0);
    Result.UVSet            = GetString(Object, TEXT("UVSet"), TEXT(""));
    Result.WrapU            = static_cast<int32>(GetInteger(Object, TEXT("WrapModeU"), 0));
    Result.WrapV            = static_cast<int32>(GetInteger(Object, TEXT("WrapModeV"), 0));
    Result.bSwapUV          = GetInteger(Object, TEXT("UVSwap"), 0) != 0;
    Result.AlphaSource      = static_cast<int32>(GetInteger(Object, TEXT("AlphaSource"), Result.AlphaSource));
    Result.bPremultiplied   = GetInteger(Object, TEXT("PremultiplyAlpha"), 1) != 0;
    Result.BlendMode        = static_cast<int32>(GetInteger(Object, TEXT("CurrentTextureBlendMode"), Result.BlendMode));
    Result.bUseMaterial     = GetInteger(Object, TEXT("UseMaterial"), 0) != 0;
    Result.bUseMipMap       = GetInteger(Object, TEXT("UseMipMap"), 0) != 0;
    GetVector(Object, TEXT("Translation"), Result.Translation);
    GetVector(Object, TEXT("Rotation"), Result.Rotation);
    GetVector(Object, TEXT("Scaling"), Result.Scaling);
    GetVector(Object, TEXT("TextureRotationPivot"), Result.RotationPivot);
    GetVector(Object, TEXT("TextureScalingPivot"), Result.ScalingPivot);

    TArray<int32> Cropping;
    if (ReadInts(Object.Node, TEXT("Cropping"), Cropping) && Cropping.Size() >= 4)
    {
        for (int32 Side = 0; Side < 4; ++Side)
        {
            Result.Cropping[Side] = Cropping[Side];
        }
    }

    TArray<int32> Videos;
    GetChildren(Texture, TEXT("Video"), nullptr, Videos);
    Result.Video = Videos.IsEmpty() ? -1 : Videos[0];
    return Result;
}

FFBXVideo FFBXScene::ReadVideo(int32 Video) const
{
    const FFBXObject& Object = Objects[Video];
    FFBXVideo Result;
    Result.FileName         = ReadText(Object.Node, TEXT("FileName"), 0);
    Result.FileName         = Result.FileName.IsEmpty() ? ReadText(Object.Node, TEXT("Filename"), 0) : Result.FileName;
    Result.RelativeFileName = ReadText(Object.Node, TEXT("RelativeFilename"), 0);
    Result.Type             = ReadText(Object.Node, TEXT("Type"), 0);
    Result.bUseMipMap       = GetInteger(Object, TEXT("UseMipMap"), 0) != 0;
    const int32 Content     = Object.Node >= 0 ? Document->FindChild(Object.Node, TEXT("Content")) : -1;
    for (int32 Index = 0; Content >= 0 && Index < Document->GetNode(Content).NumProperties && !Result.bHasContent; ++Index)
    {
        Result.bHasContent = Document->GetProperty(Document->GetNode(Content), Index).Size > 0;
    }

    return Result;
}

FFBXLayeredTexture FFBXScene::ReadLayeredTexture(int32 Texture) const
{
    const FFBXObject& Object = Objects[Texture];
    FFBXLayeredTexture Result;
    ReadInts(Object.Node, TEXT("BlendModes"), Result.BlendModes);
    ReadDoubles(Object.Node, TEXT("Alphas"), Result.Alphas);
    for (int32 Connection : Object.ChildConnections)
    {
        const FFBXConnection& Link = Connections[Connection];
        if (Link.ParentProperty.IsEmpty() && (Objects[Link.Child].Class == TEXT("Texture") || Objects[Link.Child].Class == TEXT("LayeredTexture")))
        {
            Result.Layers.Add(Link.Child);
        }
    }

    return Result;
}

bool FFBXScene::ReadVideoContent(int32 Video, TArray64<uint8>& OutBytes) const
{
    OutBytes.Clear();
    const int32 Content = Objects[Video].Node >= 0 ? Document->FindChild(Objects[Video].Node, TEXT("Content")) : -1;
    if (Content < 0)
    {
        return false;
    }

    // A binary file's raw block, or an ASCII file's base64 text, which may be split over several strings
    const FFBXNode& Node = Document->GetNode(Content);
    uint32 Bits    = 0;
    int32  NumBits = 0;
    for (int32 Index = 0; Index < Node.NumProperties; ++Index)
    {
        const FFBXProperty& Property = Document->GetProperty(Node, Index);
        const uint8*        Bytes    = Document->GetBytes(Property);
        if (Property.Type == EFBXPropertyType::Raw)
        {
            OutBytes.Append(Bytes, static_cast<int64>(Property.Size));
            continue;
        }

        if (Property.Type != EFBXPropertyType::String || Document->IsBinaryFile())
        {
            continue;
        }

        for (uint64 Character = 0; Character < Property.Size; ++Character)
        {
            const int32 Value = DecodeBase64Character(static_cast<CHAR_T>(Bytes[Character]));
            if (Value < 0)
            {
                continue;
            }

            Bits     = (Bits << 6) | static_cast<uint32>(Value);
            NumBits += 6;
            if (NumBits >= 8)
            {
                NumBits -= 8;
                OutBytes.Add(static_cast<uint8>((Bits >> NumBits) & 0xFF));
            }
        }
    }

    return !OutBytes.IsEmpty();
}
