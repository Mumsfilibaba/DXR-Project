#include "Core/Containers/StringConversion.h"
#include "Core/Filesystem/File.h"
#include "Core/Json/Json.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/Base64.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Platform/PlatformFile.h"
#include "FormatGLTF/GLTF.h"
#include "FormatGLTF/Meshopt.h"

// After the glTF 2.0 specification and the Khronos registry's KHR_ and EXT_ extensions

static constexpr uint32 BinaryMagic     = 0x46546C67;
static constexpr uint32 JsonChunkType   = 0x4E4F534A;
static constexpr uint32 BinaryChunkType = 0x004E4942;
static constexpr int64  BinaryHeaderSize = 12;

// The most values an accessor without a buffer view may have, which are zeros the file holds nothing for
static constexpr int64  MaxZeroValues    = int64(1) << 28;

// The most a byte of a compressed stream may decode to: two bits say a plane of 256 bytes is zeros
static constexpr int64  MaxMeshoptRatio  = 1024;

static uint32 ReadUint32(const uint8* Data)
{
    return static_cast<uint32>(Data[0]) | (static_cast<uint32>(Data[1]) << 8) | (static_cast<uint32>(Data[2]) << 16) | (static_cast<uint32>(Data[3]) << 24);
}

// Whether a range is inside Total bytes, for offsets and lengths that may be anything
static bool IsWithin(int64 Offset, int64 Length, int64 Total)
{
    return Offset >= 0 && Length >= 0 && Length <= Total && Offset <= Total - Length;
}

static int32 GetComponentSize(EGLTFComponentType Type)
{
    switch (Type)
    {
        case EGLTFComponentType::Byte:
        case EGLTFComponentType::UnsignedByte:  return 1;
        case EGLTFComponentType::Short:
        case EGLTFComponentType::UnsignedShort: return 2;
        default:                                return 4;
    }
}

// An element's size in a buffer view, a matrix's columns each starting on a 4-byte boundary
static int64 GetElementSize(EGLTFType Type, EGLTFComponentType ComponentType)
{
    const int32 Size = GetComponentSize(ComponentType);
    const int32 Rows = Type == EGLTFType::Mat2 ? 2 : Type == EGLTFType::Mat3 ? 3 : Type == EGLTFType::Mat4 ? 4 : 0;
    if (Rows == 0)
    {
        return static_cast<int64>(GLTF::GetNumComponents(Type)) * Size;
    }

    const int32 Column = (Rows * Size + 3) & ~3;
    return static_cast<int64>(Column) * Rows;
}

// A component's offset in an element, a matrix's columns padded as GetElementSize has them
static int64 GetComponentOffset(EGLTFType Type, EGLTFComponentType ComponentType, int32 Component)
{
    const int32 Size = GetComponentSize(ComponentType);
    const int32 Rows = Type == EGLTFType::Mat2 ? 2 : Type == EGLTFType::Mat3 ? 3 : Type == EGLTFType::Mat4 ? 4 : 0;
    if (Rows == 0)
    {
        return static_cast<int64>(Component) * Size;
    }

    const int32 Column = (Rows * Size + 3) & ~3;
    return static_cast<int64>(Component / Rows) * Column + static_cast<int64>(Component % Rows) * Size;
}

// A component as a float, a normalized integer as its fraction of the largest, a signed one not below -1, as the specification has them
static float ReadComponent(const uint8* Data, EGLTFComponentType Type, bool bNormalized)
{
    switch (Type)
    {
        case EGLTFComponentType::Float:
        {
            float Value;
            Memory::Memcpy(&Value, Data, sizeof(Value));
            return Value;
        }

        case EGLTFComponentType::Byte:
        {
            const float Value = static_cast<float>(static_cast<int8>(Data[0]));
            return bNormalized ? Math::Max(Value / 127.0f, -1.0f) : Value;
        }

        case EGLTFComponentType::UnsignedByte:
        {
            const float Value = static_cast<float>(Data[0]);
            return bNormalized ? Value / 255.0f : Value;
        }

        case EGLTFComponentType::Short:
        {
            int16 Raw;
            Memory::Memcpy(&Raw, Data, sizeof(Raw));
            const float Value = static_cast<float>(Raw);
            return bNormalized ? Math::Max(Value / 32767.0f, -1.0f) : Value;
        }

        case EGLTFComponentType::UnsignedShort:
        {
            uint16 Raw;
            Memory::Memcpy(&Raw, Data, sizeof(Raw));
            const float Value = static_cast<float>(Raw);
            return bNormalized ? Value / 65535.0f : Value;
        }

        default:
        {
            uint32 Raw;
            Memory::Memcpy(&Raw, Data, sizeof(Raw));
            return static_cast<float>(Raw);
        }
    }
}

static uint32 ReadIndex(const uint8* Data, EGLTFComponentType Type)
{
    if (Type == EGLTFComponentType::UnsignedByte)
    {
        return Data[0];
    }

    if (Type == EGLTFComponentType::UnsignedShort)
    {
        uint16 Value;
        Memory::Memcpy(&Value, Data, sizeof(Value));
        return Value;
    }

    uint32 Value;
    Memory::Memcpy(&Value, Data, sizeof(Value));
    return Value;
}

// Reads the document's JSON into its objects, checking every index as it goes; the first problem refuses the file
class FGLTFDocumentReader
{
public:
    explicit FGLTFDocumentReader(FGLTFDocument& InDocument)
        : Document(InDocument)
    {
    }

    bool Read(const FJsonValue& Root, FString& OutError)
    {
        if (!Root.IsObject())
        {
            OutError = FString(TEXT("its JSON isn't an object"));
            return false;
        }

        const FJsonValue* Asset = Root.Find(TEXT("asset"));
        Document.Version   = Asset ? GetString(*Asset, TEXT("version")) : FString();
        Document.Generator = Asset ? GetString(*Asset, TEXT("generator")) : FString();
        if (!Document.Version.StartsWith(TEXT("2.")))
        {
            OutError = Document.Version.IsEmpty() ? FString(TEXT("it has no asset version")) : FString::Printf(TEXT("it's glTF %s, and only glTF 2.0 is read"), *Document.Version);
            return false;
        }

        ReadNames(Root, TEXT("extensionsUsed"), Document.ExtensionsUsed);
        ReadNames(Root, TEXT("extensionsRequired"), Document.ExtensionsRequired);

        // Every array first, so each object's indices can be checked against the arrays it names
        const CHAR_T* const Arrays[] = { TEXT("buffers"), TEXT("bufferViews"), TEXT("accessors"), TEXT("meshes"), TEXT("nodes"), TEXT("scenes"), TEXT("skins"), TEXT("cameras"),
                                          TEXT("materials"), TEXT("textures"), TEXT("images"), TEXT("samplers"), TEXT("animations") };
        int32 Counts[13] = {};
        for (int32 Index = 0; Index < 13; ++Index)
        {
            const FJsonValue* Array = Root.Find(Arrays[Index]);
            if (Array && !Array->IsArray())
            {
                OutError = FString::Printf(TEXT("its %s isn't an array"), Arrays[Index]);
                return false;
            }

            Counts[Index] = Array ? Array->Num() : 0;
        }

        Document.Buffers.Resize(Counts[0]);
        Document.BufferViews.Resize(Counts[1]);
        Document.Accessors.Resize(Counts[2]);
        Document.Meshes.Resize(Counts[3]);
        Document.Nodes.Resize(Counts[4]);
        Document.Scenes.Resize(Counts[5]);
        Document.Skins.Resize(Counts[6]);
        Document.Cameras.Resize(Counts[7]);
        Document.Materials.Resize(Counts[8]);
        Document.Textures.Resize(Counts[9]);
        Document.Images.Resize(Counts[10]);
        Document.Samplers.Resize(Counts[11]);
        Document.Animations.Resize(Counts[12]);

        const FJsonValue* RootExtensions = Root.Find(TEXT("extensions"));
        const FJsonValue* Lights         = RootExtensions ? Find(*RootExtensions, TEXT("KHR_lights_punctual"), TEXT("lights")) : nullptr;
        const FJsonValue* Variants       = RootExtensions ? Find(*RootExtensions, TEXT("KHR_materials_variants"), TEXT("variants")) : nullptr;
        Document.Lights.Resize(Lights && Lights->IsArray() ? Lights->Num() : 0);
        for (int32 Index = 0; Variants && Variants->IsArray() && Index < Variants->Num(); ++Index)
        {
            Document.Variants.Add(GetString((*Variants)[Index], TEXT("name")));
        }

        for (int32 Index = 0; Index < Document.Buffers.Size(); ++Index)
        {
            ReadBuffer((*Root.Find(TEXT("buffers")))[Index], Document.Buffers[Index]);
        }

        for (int32 Index = 0; Index < Document.BufferViews.Size(); ++Index)
        {
            ReadBufferView((*Root.Find(TEXT("bufferViews")))[Index], Document.BufferViews[Index]);
        }

        for (int32 Index = 0; Index < Document.Accessors.Size(); ++Index)
        {
            ReadAccessor((*Root.Find(TEXT("accessors")))[Index], Document.Accessors[Index]);
        }

        for (int32 Index = 0; Index < Document.Meshes.Size(); ++Index)
        {
            ReadMesh((*Root.Find(TEXT("meshes")))[Index], Document.Meshes[Index]);
        }

        for (int32 Index = 0; Index < Document.Nodes.Size(); ++Index)
        {
            ReadNode((*Root.Find(TEXT("nodes")))[Index], Document.Nodes[Index]);
        }

        for (int32 Index = 0; Index < Document.Scenes.Size(); ++Index)
        {
            const FJsonValue& Scene = (*Root.Find(TEXT("scenes")))[Index];
            Document.Scenes[Index].Name = GetString(Scene, TEXT("name"));
            ReadIndices(Scene, TEXT("nodes"), Document.Nodes.Size(), TEXT("node"), Document.Scenes[Index].Nodes);
        }

        for (int32 Index = 0; Index < Document.Skins.Size(); ++Index)
        {
            const FJsonValue& Skin = (*Root.Find(TEXT("skins")))[Index];
            FGLTFSkin&        Out  = Document.Skins[Index];
            Out.Name                = GetString(Skin, TEXT("name"));
            Out.InverseBindMatrices = GetIndex(Skin, TEXT("inverseBindMatrices"), Document.Accessors.Size(), TEXT("accessor"));
            Out.Skeleton            = GetIndex(Skin, TEXT("skeleton"), Document.Nodes.Size(), TEXT("node"));
            ReadIndices(Skin, TEXT("joints"), Document.Nodes.Size(), TEXT("node"), Out.Joints);
        }

        for (int32 Index = 0; Index < Document.Cameras.Size(); ++Index)
        {
            ReadCamera((*Root.Find(TEXT("cameras")))[Index], Document.Cameras[Index]);
        }

        for (int32 Index = 0; Index < Document.Materials.Size(); ++Index)
        {
            ReadMaterial((*Root.Find(TEXT("materials")))[Index], Document.Materials[Index]);
        }

        for (int32 Index = 0; Index < Document.Textures.Size(); ++Index)
        {
            ReadTexture((*Root.Find(TEXT("textures")))[Index], Document.Textures[Index]);
        }

        for (int32 Index = 0; Index < Document.Images.Size(); ++Index)
        {
            const FJsonValue& Image = (*Root.Find(TEXT("images")))[Index];
            FGLTFImage&       Out   = Document.Images[Index];
            Out.Name       = GetString(Image, TEXT("name"));
            Out.Uri        = GetString(Image, TEXT("uri"));
            Out.MimeType   = GetString(Image, TEXT("mimeType"));
            Out.BufferView = GetIndex(Image, TEXT("bufferView"), Document.BufferViews.Size(), TEXT("buffer view"));
        }

        for (int32 Index = 0; Index < Document.Samplers.Size(); ++Index)
        {
            const FJsonValue& Sampler = (*Root.Find(TEXT("samplers")))[Index];
            FGLTFSampler&     Out     = Document.Samplers[Index];
            Out.Name      = GetString(Sampler, TEXT("name"));
            Out.MagFilter = GetInt32(Sampler, TEXT("magFilter"), 0);
            Out.MinFilter = GetInt32(Sampler, TEXT("minFilter"), 0);
            Out.WrapS     = GetInt32(Sampler, TEXT("wrapS"), 10497);
            Out.WrapT     = GetInt32(Sampler, TEXT("wrapT"), 10497);
        }

        for (int32 Index = 0; Index < Document.Animations.Size(); ++Index)
        {
            ReadAnimation((*Root.Find(TEXT("animations")))[Index], Document.Animations[Index]);
        }

        for (int32 Index = 0; Index < Document.Lights.Size(); ++Index)
        {
            ReadLight((*Lights)[Index], Document.Lights[Index]);
        }

        Document.Scene = GetIndex(Root, TEXT("scene"), Document.Scenes.Size(), TEXT("scene"));
        CopyExtras(Root, Document.Extras);
        if (!Error.IsEmpty())
        {
            OutError = Error;
            return false;
        }

        return LinkParents(OutError);
    }

private:
    static const FJsonValue* Find(const FJsonValue& Object, const CHAR_T* First, const CHAR_T* Second)
    {
        const FJsonValue* Inner = Object.IsObject() ? Object.Find(First) : nullptr;
        return Inner && Inner->IsObject() ? Inner->Find(Second) : nullptr;
    }

    static FString GetString(const FJsonValue& Object, const CHAR_T* Name)
    {
        const FJsonValue* Value = Object.IsObject() ? Object.Find(Name) : nullptr;
        return Value ? Value->GetStringOr(TEXT("")) : FString();
    }

    static float GetFloat(const FJsonValue& Object, const CHAR_T* Name, float Default)
    {
        const FJsonValue* Value = Object.IsObject() ? Object.Find(Name) : nullptr;
        return Value && Value->IsNumber() ? static_cast<float>(Value->GetDoubleOr(Default)) : Default;
    }

    static int64 GetInteger(const FJsonValue& Object, const CHAR_T* Name, int64 Default)
    {
        const FJsonValue* Value = Object.IsObject() ? Object.Find(Name) : nullptr;
        return Value && Value->IsNumber() ? Value->GetInt64Or(Default) : Default;
    }

    static bool GetBool(const FJsonValue& Object, const CHAR_T* Name, bool bDefault)
    {
        const FJsonValue* Value = Object.IsObject() ? Object.Find(Name) : nullptr;
        return Value ? Value->GetBoolOr(bDefault) : bDefault;
    }

    // Up to Count numbers of an array, leaving the defaults where it's missing or shorter
    static void GetFloats(const FJsonValue& Object, const CHAR_T* Name, float* OutValues, int32 Count)
    {
        const FJsonValue* Value = Object.IsObject() ? Object.Find(Name) : nullptr;
        for (int32 Index = 0; Value && Value->IsArray() && Index < Count && Index < Value->Num(); ++Index)
        {
            OutValues[Index] = static_cast<float>((*Value)[Index].GetDoubleOr(OutValues[Index]));
        }
    }

    static void ReadNames(const FJsonValue& Object, const CHAR_T* Name, TArray<FString>& OutNames)
    {
        const FJsonValue* Value = Object.Find(Name);
        for (int32 Index = 0; Value && Value->IsArray() && Index < Value->Num(); ++Index)
        {
            OutNames.Add((*Value)[Index].GetStringOr(TEXT("")));
        }
    }

    static void CopyExtras(const FJsonValue& Object, FJsonValue& OutExtras)
    {
        const FJsonValue* Extras = Object.IsObject() ? Object.Find(TEXT("extras")) : nullptr;
        if (Extras)
        {
            OutExtras = *Extras;
        }
    }

    void Fail(const FString& Message)
    {
        if (Error.IsEmpty())
        {
            Error = Message;
        }
    }

    int32 GetInt32(const FJsonValue& Object, const CHAR_T* Name, int32 Default)
    {
        const int64 Value = GetInteger(Object, Name, Default);
        if (Value < INT32_MIN || Value > INT32_MAX)
        {
            Fail(FString::Printf(TEXT("its %s is %lld, which no glTF file needs"), Name, Value));
            return Default;
        }

        return static_cast<int32>(Value);
    }

    // An index into an array of Count, or -1 where it's missing; one out of range fails the read
    int32 CheckIndex(const FJsonValue* Value, int32 Count, const CHAR_T* What)
    {
        if (!Value)
        {
            return -1;
        }

        const int64 Index = Value->GetInt64Or(-1);
        if (!Value->IsIntegral() || Index < 0 || Index >= Count)
        {
            Fail(FString::Printf(TEXT("it names %s %lld of its %d"), What, Index, Count));
            return -1;
        }

        return static_cast<int32>(Index);
    }

    int32 GetIndex(const FJsonValue& Object, const CHAR_T* Name, int32 Count, const CHAR_T* What)
    {
        return CheckIndex(Object.IsObject() ? Object.Find(Name) : nullptr, Count, What);
    }

    void ReadIndices(const FJsonValue& Object, const CHAR_T* Name, int32 Count, const CHAR_T* What, TArray<int32>& OutIndices)
    {
        const FJsonValue* Value = Object.IsObject() ? Object.Find(Name) : nullptr;
        for (int32 Index = 0; Value && Value->IsArray() && Index < Value->Num(); ++Index)
        {
            OutIndices.Add(CheckIndex(&(*Value)[Index], Count, What));
        }
    }

    void ReadAttributes(const FJsonValue* Object, TArray<FGLTFAttribute>& OutAttributes)
    {
        for (int32 Index = 0; Object && Object->IsObject() && Index < Object->NumMembers(); ++Index)
        {
            FGLTFAttribute& Attribute = OutAttributes.Emplace();
            Attribute.Name     = Object->GetMemberName(Index);
            Attribute.Accessor = CheckIndex(&Object->GetMemberValue(Index), Document.Accessors.Size(), TEXT("accessor"));
        }
    }

    void ReadBuffer(const FJsonValue& Buffer, FGLTFBuffer& Out)
    {
        Out.Name       = GetString(Buffer, TEXT("name"));
        Out.Uri        = GetString(Buffer, TEXT("uri"));
        Out.ByteLength = GetInteger(Buffer, TEXT("byteLength"), -1);
        const FJsonValue* Fallback = Find(Buffer, TEXT("extensions"), TEXT("EXT_meshopt_compression"));
        Fallback = Fallback ? Fallback : Find(Buffer, TEXT("extensions"), TEXT("KHR_meshopt_compression"));
        Out.bFallback = Fallback && GetBool(*Fallback, TEXT("fallback"), false);
        if (Out.ByteLength < 0)
        {
            Fail(FString(TEXT("a buffer has no byteLength")));
        }
    }

    void ReadBufferView(const FJsonValue& View, FGLTFBufferView& Out)
    {
        Out.Name       = GetString(View, TEXT("name"));
        Out.Buffer     = GetIndex(View, TEXT("buffer"), Document.Buffers.Size(), TEXT("buffer"));
        Out.ByteOffset = GetInteger(View, TEXT("byteOffset"), 0);
        Out.ByteLength = GetInteger(View, TEXT("byteLength"), -1);
        Out.ByteStride = GetInt32(View, TEXT("byteStride"), 0);
        Out.Target     = GetInt32(View, TEXT("target"), 0);
        if (Out.Buffer < 0 || Out.ByteStride < 0 || Out.ByteStride > 252 || !IsWithin(Out.ByteOffset, Out.ByteLength, Document.Buffers[Math::Max(Out.Buffer, 0)].ByteLength))
        {
            Fail(FString::Printf(TEXT("a buffer view's buffer, offset %lld, length %lld or stride %d isn't one its buffer holds"), Out.ByteOffset, Out.ByteLength, Out.ByteStride));
        }

        const FJsonValue* Meshopt = Find(View, TEXT("extensions"), TEXT("EXT_meshopt_compression"));
        Meshopt = Meshopt ? Meshopt : Find(View, TEXT("extensions"), TEXT("KHR_meshopt_compression"));
        if (Meshopt)
        {
            Out.bMeshopt           = true;
            Out.Meshopt.Buffer     = GetIndex(*Meshopt, TEXT("buffer"), Document.Buffers.Size(), TEXT("buffer"));
            Out.Meshopt.ByteOffset = GetInteger(*Meshopt, TEXT("byteOffset"), 0);
            Out.Meshopt.ByteLength = GetInteger(*Meshopt, TEXT("byteLength"), 0);
            Out.Meshopt.ByteStride = GetInt32(*Meshopt, TEXT("byteStride"), 0);
            Out.Meshopt.Count      = GetInt32(*Meshopt, TEXT("count"), 0);
            Out.Meshopt.Mode       = GetString(*Meshopt, TEXT("mode"));
            Out.Meshopt.Filter     = GetString(*Meshopt, TEXT("filter"));
        }
    }

    void ReadAccessor(const FJsonValue& Accessor, FGLTFAccessor& Out)
    {
        static const CHAR_T* const TypeNames[] = { TEXT("SCALAR"), TEXT("VEC2"), TEXT("VEC3"), TEXT("VEC4"), TEXT("MAT2"), TEXT("MAT3"), TEXT("MAT4") };
        Out.Name        = GetString(Accessor, TEXT("name"));
        Out.BufferView  = GetIndex(Accessor, TEXT("bufferView"), Document.BufferViews.Size(), TEXT("buffer view"));
        Out.ByteOffset  = GetInteger(Accessor, TEXT("byteOffset"), 0);
        Out.bNormalized = GetBool(Accessor, TEXT("normalized"), false);
        Out.Count       = GetInt32(Accessor, TEXT("count"), -1);

        const int64  Component = GetInteger(Accessor, TEXT("componentType"), 0);
        const FString Type     = GetString(Accessor, TEXT("type"));
        bool bType = false;
        for (int32 Index = 0; Index < 7; ++Index)
        {
            if (Type == TypeNames[Index])
            {
                Out.Type = static_cast<EGLTFType>(Index);
                bType    = true;
            }
        }

        const bool bComponent = Component == 5120 || Component == 5121 || Component == 5122 || Component == 5123 || Component == 5125 || Component == 5126;
        Out.ComponentType = static_cast<EGLTFComponentType>(bComponent ? Component : 5126);
        if (!bType || !bComponent || Out.Count < 0 || Out.ByteOffset < 0)
        {
            Fail(FString::Printf(TEXT("an accessor's type '%s', component type %lld, count %d or offset %lld isn't glTF's"), *Type, Component, Out.Count, Out.ByteOffset));
        }

        const FJsonValue* Min = Accessor.Find(TEXT("min"));
        const FJsonValue* Max = Accessor.Find(TEXT("max"));
        for (int32 Index = 0; Min && Min->IsArray() && Index < Min->Num(); ++Index)
        {
            Out.Min.Add((*Min)[Index].GetDoubleOr(0.0));
        }

        for (int32 Index = 0; Max && Max->IsArray() && Index < Max->Num(); ++Index)
        {
            Out.Max.Add((*Max)[Index].GetDoubleOr(0.0));
        }

        const FJsonValue* Sparse = Accessor.Find(TEXT("sparse"));
        if (Sparse && Sparse->IsObject())
        {
            const FJsonValue* Indices = Sparse->Find(TEXT("indices"));
            const FJsonValue* Values  = Sparse->Find(TEXT("values"));
            Out.bSparse        = true;
            Out.Sparse.Count   = GetInt32(*Sparse, TEXT("count"), -1);
            if (!Indices || !Values || Out.Sparse.Count < 1 || Out.Sparse.Count > Out.Count)
            {
                Fail(FString::Printf(TEXT("an accessor's sparse values of count %d aren't glTF's"), Out.Sparse.Count));
                return;
            }

            const int64 IndexType = GetInteger(*Indices, TEXT("componentType"), 0);
            Out.Sparse.IndicesBufferView    = GetIndex(*Indices, TEXT("bufferView"), Document.BufferViews.Size(), TEXT("buffer view"));
            Out.Sparse.IndicesByteOffset    = GetInteger(*Indices, TEXT("byteOffset"), 0);
            Out.Sparse.IndicesComponentType = static_cast<EGLTFComponentType>(IndexType);
            Out.Sparse.ValuesBufferView     = GetIndex(*Values, TEXT("bufferView"), Document.BufferViews.Size(), TEXT("buffer view"));
            Out.Sparse.ValuesByteOffset     = GetInteger(*Values, TEXT("byteOffset"), 0);
            if ((IndexType != 5121 && IndexType != 5123 && IndexType != 5125) || Out.Sparse.IndicesBufferView < 0 || Out.Sparse.ValuesBufferView < 0 ||
                Out.Sparse.IndicesByteOffset < 0 || Out.Sparse.ValuesByteOffset < 0)
            {
                Fail(FString(TEXT("an accessor's sparse indices or values aren't in buffer views, or the indices aren't unsigned integers")));
            }
        }
    }

    void ReadTextureInfo(const FJsonValue* Info, const CHAR_T* ScaleName, FGLTFTextureInfo& Out)
    {
        if (!Info || !Info->IsObject())
        {
            return;
        }

        Out.Texture  = GetIndex(*Info, TEXT("index"), Document.Textures.Size(), TEXT("texture"));
        Out.TexCoord = GetInt32(*Info, TEXT("texCoord"), 0);
        Out.Scale    = ScaleName ? GetFloat(*Info, ScaleName, 1.0f) : 1.0f;

        const FJsonValue* Transform = Find(*Info, TEXT("extensions"), TEXT("KHR_texture_transform"));
        if (Transform && Transform->IsObject())
        {
            Out.bHasTransform = true;
            GetFloats(*Transform, TEXT("offset"), Out.Transform.Offset, 2);
            GetFloats(*Transform, TEXT("scale"), Out.Transform.Scale, 2);
            Out.Transform.Rotation = GetFloat(*Transform, TEXT("rotation"), 0.0f);
            Out.Transform.TexCoord = GetInt32(*Transform, TEXT("texCoord"), -1);
        }
    }

    void ReadMaterial(const FJsonValue& Material, FGLTFMaterial& Out)
    {
        Out.Name = GetString(Material, TEXT("name"));
        const FJsonValue* PBR = Material.Find(TEXT("pbrMetallicRoughness"));
        if (PBR && PBR->IsObject())
        {
            GetFloats(*PBR, TEXT("baseColorFactor"), Out.BaseColorFactor, 4);
            Out.MetallicFactor  = GetFloat(*PBR, TEXT("metallicFactor"), 1.0f);
            Out.RoughnessFactor = GetFloat(*PBR, TEXT("roughnessFactor"), 1.0f);
            ReadTextureInfo(PBR->Find(TEXT("baseColorTexture")), nullptr, Out.BaseColorTexture);
            ReadTextureInfo(PBR->Find(TEXT("metallicRoughnessTexture")), nullptr, Out.MetallicRoughnessTexture);
        }

        ReadTextureInfo(Material.Find(TEXT("normalTexture")), TEXT("scale"), Out.NormalTexture);
        ReadTextureInfo(Material.Find(TEXT("occlusionTexture")), TEXT("strength"), Out.OcclusionTexture);
        ReadTextureInfo(Material.Find(TEXT("emissiveTexture")), nullptr, Out.EmissiveTexture);
        GetFloats(Material, TEXT("emissiveFactor"), Out.EmissiveFactor, 3);

        const FString AlphaMode = GetString(Material, TEXT("alphaMode"));
        Out.AlphaMode    = AlphaMode == TEXT("MASK") ? EGLTFAlphaMode::Mask : AlphaMode == TEXT("BLEND") ? EGLTFAlphaMode::Blend : EGLTFAlphaMode::Opaque;
        Out.AlphaCutoff  = GetFloat(Material, TEXT("alphaCutoff"), 0.5f);
        Out.bDoubleSided = GetBool(Material, TEXT("doubleSided"), false);
        CopyExtras(Material, Out.Extras);

        const FJsonValue* Extensions = Material.Find(TEXT("extensions"));
        if (!Extensions || !Extensions->IsObject())
        {
            return;
        }

        Out.bUnlit = Extensions->Find(TEXT("KHR_materials_unlit")) != nullptr;
        if (const FJsonValue* SpecularGlossiness = Extensions->Find(TEXT("KHR_materials_pbrSpecularGlossiness")))
        {
            Out.bSpecularGlossiness = true;
            GetFloats(*SpecularGlossiness, TEXT("diffuseFactor"), Out.DiffuseFactor, 4);
            GetFloats(*SpecularGlossiness, TEXT("specularFactor"), Out.SpecularGlossinessSpecularFactor, 3);
            Out.GlossinessFactor = GetFloat(*SpecularGlossiness, TEXT("glossinessFactor"), 1.0f);
            ReadTextureInfo(SpecularGlossiness->Find(TEXT("diffuseTexture")), nullptr, Out.DiffuseTexture);
            ReadTextureInfo(SpecularGlossiness->Find(TEXT("specularGlossinessTexture")), nullptr, Out.SpecularGlossinessTexture);
        }

        if (const FJsonValue* Strength = Extensions->Find(TEXT("KHR_materials_emissive_strength")))
        {
            Out.bEmissiveStrength = true;
            Out.EmissiveStrength  = GetFloat(*Strength, TEXT("emissiveStrength"), 1.0f);
        }

        if (const FJsonValue* Ior = Extensions->Find(TEXT("KHR_materials_ior")))
        {
            Out.bIor = true;
            Out.Ior  = GetFloat(*Ior, TEXT("ior"), 1.5f);
        }

        if (const FJsonValue* Transmission = Extensions->Find(TEXT("KHR_materials_transmission")))
        {
            Out.bTransmission      = true;
            Out.TransmissionFactor = GetFloat(*Transmission, TEXT("transmissionFactor"), 0.0f);
            ReadTextureInfo(Transmission->Find(TEXT("transmissionTexture")), nullptr, Out.TransmissionTexture);
        }

        if (const FJsonValue* Volume = Extensions->Find(TEXT("KHR_materials_volume")))
        {
            Out.bVolume             = true;
            Out.ThicknessFactor     = GetFloat(*Volume, TEXT("thicknessFactor"), 0.0f);
            Out.AttenuationDistance = GetFloat(*Volume, TEXT("attenuationDistance"), 0.0f);
            GetFloats(*Volume, TEXT("attenuationColor"), Out.AttenuationColor, 3);
            ReadTextureInfo(Volume->Find(TEXT("thicknessTexture")), nullptr, Out.ThicknessTexture);
        }

        if (const FJsonValue* Specular = Extensions->Find(TEXT("KHR_materials_specular")))
        {
            Out.bSpecular      = true;
            Out.SpecularFactor = GetFloat(*Specular, TEXT("specularFactor"), 1.0f);
            GetFloats(*Specular, TEXT("specularColorFactor"), Out.SpecularColorFactor, 3);
            ReadTextureInfo(Specular->Find(TEXT("specularTexture")), nullptr, Out.SpecularTexture);
            ReadTextureInfo(Specular->Find(TEXT("specularColorTexture")), nullptr, Out.SpecularColorTexture);
        }

        if (const FJsonValue* Clearcoat = Extensions->Find(TEXT("KHR_materials_clearcoat")))
        {
            Out.bClearcoat               = true;
            Out.ClearcoatFactor          = GetFloat(*Clearcoat, TEXT("clearcoatFactor"), 0.0f);
            Out.ClearcoatRoughnessFactor = GetFloat(*Clearcoat, TEXT("clearcoatRoughnessFactor"), 0.0f);
            ReadTextureInfo(Clearcoat->Find(TEXT("clearcoatTexture")), nullptr, Out.ClearcoatTexture);
            ReadTextureInfo(Clearcoat->Find(TEXT("clearcoatRoughnessTexture")), nullptr, Out.ClearcoatRoughnessTexture);
            ReadTextureInfo(Clearcoat->Find(TEXT("clearcoatNormalTexture")), TEXT("scale"), Out.ClearcoatNormalTexture);
        }

        if (const FJsonValue* Sheen = Extensions->Find(TEXT("KHR_materials_sheen")))
        {
            Out.bSheen               = true;
            Out.SheenRoughnessFactor = GetFloat(*Sheen, TEXT("sheenRoughnessFactor"), 0.0f);
            GetFloats(*Sheen, TEXT("sheenColorFactor"), Out.SheenColorFactor, 3);
            ReadTextureInfo(Sheen->Find(TEXT("sheenColorTexture")), nullptr, Out.SheenColorTexture);
            ReadTextureInfo(Sheen->Find(TEXT("sheenRoughnessTexture")), nullptr, Out.SheenRoughnessTexture);
        }

        if (const FJsonValue* Iridescence = Extensions->Find(TEXT("KHR_materials_iridescence")))
        {
            Out.bIridescence                = true;
            Out.IridescenceFactor           = GetFloat(*Iridescence, TEXT("iridescenceFactor"), 0.0f);
            Out.IridescenceIor              = GetFloat(*Iridescence, TEXT("iridescenceIor"), 1.3f);
            Out.IridescenceThicknessMinimum = GetFloat(*Iridescence, TEXT("iridescenceThicknessMinimum"), 100.0f);
            Out.IridescenceThicknessMaximum = GetFloat(*Iridescence, TEXT("iridescenceThicknessMaximum"), 400.0f);
            ReadTextureInfo(Iridescence->Find(TEXT("iridescenceTexture")), nullptr, Out.IridescenceTexture);
            ReadTextureInfo(Iridescence->Find(TEXT("iridescenceThicknessTexture")), nullptr, Out.IridescenceThicknessTexture);
        }

        if (const FJsonValue* Diffuse = Extensions->Find(TEXT("KHR_materials_diffuse_transmission")))
        {
            Out.bDiffuseTransmission      = true;
            Out.DiffuseTransmissionFactor = GetFloat(*Diffuse, TEXT("diffuseTransmissionFactor"), 0.0f);
            GetFloats(*Diffuse, TEXT("diffuseTransmissionColorFactor"), Out.DiffuseTransmissionColorFactor, 3);
            ReadTextureInfo(Diffuse->Find(TEXT("diffuseTransmissionTexture")), nullptr, Out.DiffuseTransmissionTexture);
            ReadTextureInfo(Diffuse->Find(TEXT("diffuseTransmissionColorTexture")), nullptr, Out.DiffuseTransmissionColorTexture);
        }

        if (const FJsonValue* Anisotropy = Extensions->Find(TEXT("KHR_materials_anisotropy")))
        {
            Out.bAnisotropy        = true;
            Out.AnisotropyStrength = GetFloat(*Anisotropy, TEXT("anisotropyStrength"), 0.0f);
            Out.AnisotropyRotation = GetFloat(*Anisotropy, TEXT("anisotropyRotation"), 0.0f);
            ReadTextureInfo(Anisotropy->Find(TEXT("anisotropyTexture")), nullptr, Out.AnisotropyTexture);
        }

        if (const FJsonValue* Dispersion = Extensions->Find(TEXT("KHR_materials_dispersion")))
        {
            Out.bDispersion = true;
            Out.Dispersion  = GetFloat(*Dispersion, TEXT("dispersion"), 0.0f);
        }
    }

    void ReadTexture(const FJsonValue& Texture, FGLTFTexture& Out)
    {
        Out.Name    = GetString(Texture, TEXT("name"));
        Out.Sampler = GetIndex(Texture, TEXT("sampler"), Document.Samplers.Size(), TEXT("sampler"));
        Out.Source  = GetIndex(Texture, TEXT("source"), Document.Images.Size(), TEXT("image"));
        if (const FJsonValue* Basisu = Find(Texture, TEXT("extensions"), TEXT("KHR_texture_basisu")))
        {
            Out.BasisuSource = GetIndex(*Basisu, TEXT("source"), Document.Images.Size(), TEXT("image"));
        }

        if (const FJsonValue* Webp = Find(Texture, TEXT("extensions"), TEXT("EXT_texture_webp")))
        {
            Out.WebpSource = GetIndex(*Webp, TEXT("source"), Document.Images.Size(), TEXT("image"));
        }
    }

    void ReadMesh(const FJsonValue& Mesh, FGLTFMesh& Out)
    {
        Out.Name = GetString(Mesh, TEXT("name"));
        CopyExtras(Mesh, Out.Extras);
        const FJsonValue* Weights = Mesh.Find(TEXT("weights"));
        for (int32 Index = 0; Weights && Weights->IsArray() && Index < Weights->Num(); ++Index)
        {
            Out.Weights.Add(static_cast<float>((*Weights)[Index].GetDoubleOr(0.0)));
        }

        const FJsonValue* Primitives = Mesh.Find(TEXT("primitives"));
        for (int32 Index = 0; Primitives && Primitives->IsArray() && Index < Primitives->Num(); ++Index)
        {
            const FJsonValue& Primitive = (*Primitives)[Index];
            FGLTFPrimitive&   Target    = Out.Primitives.Emplace();
            ReadAttributes(Primitive.Find(TEXT("attributes")), Target.Attributes);
            Target.Indices  = GetIndex(Primitive, TEXT("indices"), Document.Accessors.Size(), TEXT("accessor"));
            Target.Material = GetIndex(Primitive, TEXT("material"), Document.Materials.Size(), TEXT("material"));
            const int64 Mode = GetInteger(Primitive, TEXT("mode"), 4);
            if (Mode < 0 || Mode > 6)
            {
                Fail(FString::Printf(TEXT("a primitive's mode is %lld, which isn't glTF's"), Mode));
            }

            Target.Mode = static_cast<EGLTFPrimitiveMode>(Math::Clamp<int64>(Mode, 0, 6));
            CopyExtras(Primitive, Target.Extras);

            const FJsonValue* Targets = Primitive.Find(TEXT("targets"));
            for (int32 MorphTarget = 0; Targets && Targets->IsArray() && MorphTarget < Targets->Num(); ++MorphTarget)
            {
                ReadAttributes(&(*Targets)[MorphTarget], Target.Targets.Emplace());
            }

            if (const FJsonValue* Draco = Find(Primitive, TEXT("extensions"), TEXT("KHR_draco_mesh_compression")))
            {
                Target.bDraco           = true;
                Target.Draco.BufferView = GetIndex(*Draco, TEXT("bufferView"), Document.BufferViews.Size(), TEXT("buffer view"));
                for (int32 Member = 0; Draco->IsObject() && Draco->Find(TEXT("attributes")) && Member < Draco->Find(TEXT("attributes"))->NumMembers(); ++Member)
                {
                    FGLTFAttribute& Attribute = Target.Draco.Attributes.Emplace();
                    Attribute.Name     = Draco->Find(TEXT("attributes"))->GetMemberName(Member);
                    Attribute.Accessor = static_cast<int32>(Draco->Find(TEXT("attributes"))->GetMemberValue(Member).GetInt64Or(-1));
                }
            }

            const FJsonValue* Mappings = Find(Primitive, TEXT("extensions"), TEXT("KHR_materials_variants"));
            Mappings = Mappings && Mappings->IsObject() ? Mappings->Find(TEXT("mappings")) : nullptr;
            for (int32 Mapping = 0; Mappings && Mappings->IsArray() && Mapping < Mappings->Num(); ++Mapping)
            {
                FGLTFVariantMapping& Variant = Target.VariantMappings.Emplace();
                Variant.Material = GetIndex((*Mappings)[Mapping], TEXT("material"), Document.Materials.Size(), TEXT("material"));
                ReadIndices((*Mappings)[Mapping], TEXT("variants"), Document.Variants.Size(), TEXT("variant"), Variant.Variants);
            }
        }
    }

    void ReadNode(const FJsonValue& Node, FGLTFNode& Out)
    {
        Out.Name   = GetString(Node, TEXT("name"));
        Out.Mesh   = GetIndex(Node, TEXT("mesh"), Document.Meshes.Size(), TEXT("mesh"));
        Out.Skin   = GetIndex(Node, TEXT("skin"), Document.Skins.Size(), TEXT("skin"));
        Out.Camera = GetIndex(Node, TEXT("camera"), Document.Cameras.Size(), TEXT("camera"));
        ReadIndices(Node, TEXT("children"), Document.Nodes.Size(), TEXT("node"), Out.Children);
        CopyExtras(Node, Out.Extras);

        const FJsonValue* Matrix = Node.Find(TEXT("matrix"));
        Out.bHasMatrix = Matrix && Matrix->IsArray() && Matrix->Num() == 16;
        GetFloats(Node, TEXT("matrix"), Out.Matrix, 16);
        GetFloats(Node, TEXT("translation"), Out.Translation, 3);
        GetFloats(Node, TEXT("rotation"), Out.Rotation, 4);
        GetFloats(Node, TEXT("scale"), Out.Scale, 3);

        const FJsonValue* Weights = Node.Find(TEXT("weights"));
        for (int32 Index = 0; Weights && Weights->IsArray() && Index < Weights->Num(); ++Index)
        {
            Out.Weights.Add(static_cast<float>((*Weights)[Index].GetDoubleOr(0.0)));
        }

        if (const FJsonValue* Light = Find(Node, TEXT("extensions"), TEXT("KHR_lights_punctual")))
        {
            Out.Light = GetIndex(*Light, TEXT("light"), Document.Lights.Size(), TEXT("light"));
        }

        if (const FJsonValue* Instancing = Find(Node, TEXT("extensions"), TEXT("EXT_mesh_gpu_instancing")))
        {
            Out.bGpuInstancing = true;
            ReadAttributes(Instancing->IsObject() ? Instancing->Find(TEXT("attributes")) : nullptr, Out.InstancingAttributes);
        }
    }

    void ReadCamera(const FJsonValue& Camera, FGLTFCamera& Out)
    {
        Out.Name          = GetString(Camera, TEXT("name"));
        Out.bOrthographic = GetString(Camera, TEXT("type")) == TEXT("orthographic");
        const FJsonValue* Data = Camera.Find(Out.bOrthographic ? TEXT("orthographic") : TEXT("perspective"));
        if (!Data || !Data->IsObject())
        {
            Fail(FString::Printf(TEXT("the camera '%s' has no %s properties"), *Out.Name, Out.bOrthographic ? TEXT("orthographic") : TEXT("perspective")));
            return;
        }

        Out.AspectRatio = GetFloat(*Data, TEXT("aspectRatio"), 0.0f);
        Out.YFov        = GetFloat(*Data, TEXT("yfov"), 0.0f);
        Out.ZFar        = GetFloat(*Data, TEXT("zfar"), 0.0f);
        Out.ZNear       = GetFloat(*Data, TEXT("znear"), 0.0f);
        Out.XMag        = GetFloat(*Data, TEXT("xmag"), 0.0f);
        Out.YMag        = GetFloat(*Data, TEXT("ymag"), 0.0f);
    }

    void ReadLight(const FJsonValue& Light, FGLTFLight& Out)
    {
        const FString Type = GetString(Light, TEXT("type"));
        Out.Name      = GetString(Light, TEXT("name"));
        Out.Type      = Type == TEXT("directional") ? EGLTFLightType::Directional : Type == TEXT("spot") ? EGLTFLightType::Spot : EGLTFLightType::Point;
        Out.Intensity = GetFloat(Light, TEXT("intensity"), 1.0f);
        Out.Range     = GetFloat(Light, TEXT("range"), 0.0f);
        GetFloats(Light, TEXT("color"), Out.Color, 3);
        if (const FJsonValue* Spot = Light.Find(TEXT("spot")))
        {
            Out.InnerConeAngle = GetFloat(*Spot, TEXT("innerConeAngle"), 0.0f);
            Out.OuterConeAngle = GetFloat(*Spot, TEXT("outerConeAngle"), 0.785398163f);
        }
    }

    void ReadAnimation(const FJsonValue& Animation, FGLTFAnimation& Out)
    {
        Out.Name = GetString(Animation, TEXT("name"));
        const FJsonValue* Samplers = Animation.Find(TEXT("samplers"));
        for (int32 Index = 0; Samplers && Samplers->IsArray() && Index < Samplers->Num(); ++Index)
        {
            FGLTFAnimationSampler& Sampler = Out.Samplers.Emplace();
            Sampler.Input         = GetIndex((*Samplers)[Index], TEXT("input"), Document.Accessors.Size(), TEXT("accessor"));
            Sampler.Output        = GetIndex((*Samplers)[Index], TEXT("output"), Document.Accessors.Size(), TEXT("accessor"));
            Sampler.Interpolation = GetString((*Samplers)[Index], TEXT("interpolation"));
        }

        const FJsonValue* Channels = Animation.Find(TEXT("channels"));
        for (int32 Index = 0; Channels && Channels->IsArray() && Index < Channels->Num(); ++Index)
        {
            const FJsonValue&      Channel = (*Channels)[Index];
            FGLTFAnimationChannel& Target  = Out.Channels.Emplace();
            Target.Sampler = GetIndex(Channel, TEXT("sampler"), Out.Samplers.Size(), TEXT("animation sampler"));
            const FJsonValue* ChannelTarget = Channel.Find(TEXT("target"));
            if (ChannelTarget)
            {
                Target.Node = GetIndex(*ChannelTarget, TEXT("node"), Document.Nodes.Size(), TEXT("node"));
                Target.Path = GetString(*ChannelTarget, TEXT("path"));
            }
        }
    }

    // Each node's parent from the children lists; a node with two parents, or one that's its own ancestor, refuses the file
    bool LinkParents(FString& OutError)
    {
        for (int32 Node = 0; Node < Document.Nodes.Size(); ++Node)
        {
            for (int32 Child : Document.Nodes[Node].Children)
            {
                if (Document.Nodes[Child].Parent >= 0)
                {
                    OutError = FString::Printf(TEXT("node %d has more than one parent"), Child);
                    return false;
                }

                Document.Nodes[Child].Parent = Node;
            }
        }

        // Up from each node to the first an earlier walk came through, whose ancestors it has seen; one this walk came through is its own
        TArray<int32> Walks(Document.Nodes.Size(), -1);
        for (int32 Node = 0; Node < Document.Nodes.Size(); ++Node)
        {
            int32 Ancestor = Node;
            while (Ancestor >= 0 && Walks[Ancestor] < 0)
            {
                Walks[Ancestor] = Node;
                Ancestor        = Document.Nodes[Ancestor].Parent;
            }

            if (Ancestor >= 0 && Walks[Ancestor] == Node)
            {
                OutError = FString::Printf(TEXT("node %d is its own ancestor"), Ancestor);
                return false;
            }
        }

        return true;
    }

    FGLTFDocument& Document;
    FString        Error;
};

int32 FGLTFPrimitive::FindAttribute(const CHAR_T* Name) const
{
    for (const FGLTFAttribute& Attribute : Attributes)
    {
        if (Attribute.Name == Name)
        {
            return Attribute.Accessor;
        }
    }

    return -1;
}

bool GLTF::IsBinary(const uint8* Data, int64 Size)
{
    return Size >= BinaryHeaderSize && ReadUint32(Data) == BinaryMagic;
}

bool GLTF::Read(const uint8* Data, int64 Size, FGLTFDocument& OutDocument, FString& OutError)
{
    TRACE_SCOPE(TEXT("glTF: read"));
    OutDocument = FGLTFDocument();

    // A binary file is its header, then a JSON chunk and an optional BIN chunk, each a length and a type
    const uint8*    Json       = Data;
    int64           JsonSize   = Size;
    const uint8*    Binary     = nullptr;
    int64           BinarySize = 0;
    if (IsBinary(Data, Size))
    {
        const uint32 Version = ReadUint32(Data + 4);
        const int64  Length  = ReadUint32(Data + 8);
        if (Version != 2 || Length > Size || Length < BinaryHeaderSize + 8)
        {
            OutError = FString::Printf(TEXT("its binary header says version %u and %lld bytes, of the file's %lld"), Version, Length, Size);
            return false;
        }

        int64 Offset = BinaryHeaderSize;
        for (int32 Chunk = 0; Offset + 8 <= Length; ++Chunk)
        {
            const int64  ChunkSize = ReadUint32(Data + Offset);
            const uint32 Type      = ReadUint32(Data + Offset + 4);
            if (Offset + 8 + ChunkSize > Length)
            {
                OutError = FString::Printf(TEXT("its chunk %d runs past the file"), Chunk);
                return false;
            }

            if (Chunk == 0 && Type != JsonChunkType)
            {
                OutError = FString(TEXT("its first chunk isn't JSON"));
                return false;
            }

            if (Chunk == 0)
            {
                Json     = Data + Offset + 8;
                JsonSize = ChunkSize;
            }
            else if (Chunk == 1 && Type == BinaryChunkType)
            {
                Binary     = Data + Offset + 8;
                BinarySize = ChunkSize;
            }

            Offset += 8 + ChunkSize;
        }
    }

    if (JsonSize > INT32_MAX)
    {
        OutError = FString::Printf(TEXT("its JSON is %lld bytes, and at most %d are read"), JsonSize, INT32_MAX);
        return false;
    }

    // UTF-8 JSON, whose byte order mark the JSON reader passes over
    const FString Text = StringCast<CHAR_T>(reinterpret_cast<const ANSICHAR*>(Json), static_cast<int32>(JsonSize)).ToString();
    FJsonValue    Root;
    FJsonError    JsonError;
    if (!Json::Parse(FStringView(Text), Root, &JsonError))
    {
        OutError = FString::Printf(TEXT("its JSON can't be read: line %d: %s"), JsonError.Line, *JsonError.Message);
        return false;
    }

    FGLTFDocumentReader Reader(OutDocument);
    if (!Reader.Read(Root, OutError))
    {
        return false;
    }

    // The binary chunk is the first buffer, which has no URI; data URIs are decoded here
    for (int32 Index = 0; Index < OutDocument.Buffers.Size(); ++Index)
    {
        FGLTFBuffer& Buffer = OutDocument.Buffers[Index];
        if (Buffer.Uri.IsEmpty() && Index == 0 && Binary)
        {
            if (BinarySize < Buffer.ByteLength)
            {
                OutError = FString::Printf(TEXT("its binary chunk has %lld bytes of the %lld its first buffer needs"), BinarySize, Buffer.ByteLength);
                return false;
            }

            Buffer.Data.Append(Binary, Buffer.ByteLength);
            Buffer.bLoaded = true;
        }
        else if (Buffer.Uri.StartsWith(TEXT("data:")))
        {
            if (!DecodeDataUri(Buffer.Uri, Buffer.Data) || Buffer.Data.Size() < Buffer.ByteLength)
            {
                OutError = FString::Printf(TEXT("buffer %d's data URI isn't base64 of its %lld bytes"), Index, Buffer.ByteLength);
                return false;
            }

            Buffer.bLoaded = true;
        }
        else if (Buffer.Uri.IsEmpty() && !Buffer.bFallback)
        {
            OutError = FString::Printf(TEXT("buffer %d has no URI, and isn't a binary file's chunk or a meshopt fallback"), Index);
            return false;
        }
    }

    return true;
}

bool GLTF::LoadBuffers(FGLTFDocument& Document, const FString& Directory, FString& OutError)
{
    for (int32 Index = 0; Index < Document.Buffers.Size(); ++Index)
    {
        FGLTFBuffer& Buffer = Document.Buffers[Index];
        if (Buffer.bLoaded || Buffer.bFallback)
        {
            continue;
        }

        const FString           Path       = File::CombinePath(Directory, DecodeUri(Buffer.Uri));
        TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(Path);
        if (!FileHandle || !File::ReadFile(FileHandle.Get(), Buffer.Data) || Buffer.Data.Size() < Buffer.ByteLength)
        {
            OutError = FString::Printf(TEXT("buffer %d's file '%s' can't be read, or is shorter than its %lld bytes"), Index, *Path, Buffer.ByteLength);
            return false;
        }

        Buffer.bLoaded = true;
    }

    // Each compressed view decodes from its own buffer, its byte length the decoded elements'
    for (int32 Index = 0; Index < Document.BufferViews.Size(); ++Index)
    {
        FGLTFBufferView&               View        = Document.BufferViews[Index];
        const FGLTFMeshoptCompression& Compression = View.Meshopt;
        if (!View.bMeshopt || View.bDecoded)
        {
            continue;
        }

        const FGLTFBuffer* Source = Compression.Buffer >= 0 ? &Document.Buffers[Compression.Buffer] : nullptr;
        if (!Source || !Source->bLoaded || !IsWithin(Compression.ByteOffset, Compression.ByteLength, Source->Data.Size()) || Compression.Count < 0 || Compression.ByteStride <= 0 || static_cast<int64>(Compression.Count) * Compression.ByteStride != View.ByteLength)
        {
            OutError = FString::Printf(TEXT("buffer view %d's meshopt buffer, range, count %d or stride %d isn't one its buffers hold"), Index, Compression.Count, Compression.ByteStride);
            return false;
        }

        // An index takes a byte at least and a triangle's three one between them, so a count the stream can't hold isn't given memory
        const int64 MinimumSize = Compression.Mode == TEXT("TRIANGLES") ? Compression.Count / 3 : Compression.Mode == TEXT("INDICES") ? Compression.Count : View.ByteLength / MaxMeshoptRatio;
        if (Compression.ByteLength < MinimumSize)
        {
            OutError = FString::Printf(TEXT("buffer view %d can't be decoded: its stream of %lld bytes can't hold %d elements of %d bytes"), Index, Compression.ByteLength, Compression.Count, Compression.ByteStride);
            return false;
        }

        FString      Error;
        const uint8* Bytes = Source->Data.Data() + Compression.ByteOffset;
        View.Decoded.Reset(View.ByteLength, 0);
        bool bDecoded = false;
        if (Compression.Mode == TEXT("ATTRIBUTES"))
        {
            // Blender 5.2 writes animation rotations of 8 bytes a quaternion in a view of 16-byte elements, which meshoptimizer decodes
            if (Compression.Filter == TEXT("QUATERNION") && Compression.ByteStride != 8)
            {
                Document.Warnings.Add(FString::Printf(TEXT("buffer view %d gives quaternions a stride of %d, where the specification allows 8; they're read as 8-byte elements from its start, as meshoptimizer reads them"),
                                                      Index, Compression.ByteStride));
            }

            bDecoded = Meshopt::DecodeVertexBuffer(View.Decoded.Data(), Compression.Count, Compression.ByteStride, Bytes, Compression.ByteLength, Error) &&
                       Meshopt::ApplyFilter(Compression.Filter, View.Decoded.Data(), Compression.Count, Compression.ByteStride, Error);
        }
        else if ((Compression.Mode == TEXT("TRIANGLES") || Compression.Mode == TEXT("INDICES")) && (Compression.Filter.IsEmpty() || Compression.Filter == TEXT("NONE")))
        {
            bDecoded = Compression.Mode == TEXT("TRIANGLES") ? Meshopt::DecodeIndexBuffer(View.Decoded.Data(), Compression.Count, Compression.ByteStride, Bytes, Compression.ByteLength, Error)
                                                            : Meshopt::DecodeIndexSequence(View.Decoded.Data(), Compression.Count, Compression.ByteStride, Bytes, Compression.ByteLength, Error);
        }
        else
        {
            Error = FString::Printf(TEXT("mode %s with filter %s isn't meshopt's"), *Compression.Mode, *Compression.Filter);
        }

        if (!bDecoded)
        {
            OutError = FString::Printf(TEXT("buffer view %d can't be decoded: %s"), Index, *Error);
            return false;
        }

        View.bDecoded = true;
    }

    return true;
}

FString GLTF::DecodeUri(const FString& Uri)
{
    const auto HexValue = [](CHAR_T Character)
    {
        return Character >= '0' && Character <= '9' ? Character - '0' : Character >= 'a' && Character <= 'f' ? Character - 'a' + 10
             : Character >= 'A' && Character <= 'F' ? Character - 'A' + 10 : -1;
    };

    // Percent escapes are bytes of UTF-8
    const TStringConversion<ANSICHAR, CHAR_T> Encoded = StringCast<ANSICHAR>(Uri);
    const ANSICHAR*                           Text    = Encoded.Get();
    TArray<ANSICHAR>                          Bytes;
    for (int32 Index = 0; Index < Encoded.Length(); ++Index)
    {
        if (Text[Index] == '%' && Index + 2 < Encoded.Length() && HexValue(Text[Index + 1]) >= 0 && HexValue(Text[Index + 2]) >= 0)
        {
            Bytes.Add(static_cast<ANSICHAR>(HexValue(Text[Index + 1]) * 16 + HexValue(Text[Index + 2])));
            Index += 2;
        }
        else
        {
            Bytes.Add(Text[Index]);
        }
    }

    return StringCast<CHAR_T>(Bytes.Data(), Bytes.Size()).ToString();
}

bool GLTF::DecodeDataUri(const FString& Uri, TArray64<uint8>& OutBytes, FString* OutMimeType)
{
    int32 Comma = 0;
    while (Comma < Uri.Length() && Uri[Comma] != ',')
    {
        ++Comma;
    }

    if (!Uri.StartsWith(TEXT("data:")) || Comma >= Uri.Length() || !Uri.SubString(0, Comma).EndsWith(TEXT(";base64")))
    {
        return false;
    }

    if (OutMimeType)
    {
        *OutMimeType = Uri.SubString(5, Comma - 5 - 7);
    }

    const TStringConversion<ANSICHAR, CHAR_T> Text = StringCast<ANSICHAR>(*Uri + Comma + 1, Uri.Length() - Comma - 1);
    FBase64Decoder                            Decoder;
    OutBytes.Clear();
    Decoder.Decode(reinterpret_cast<const uint8*>(Text.Get()), Text.Length(), OutBytes);
    return true;
}

const uint8* GLTF::GetBufferViewData(const FGLTFDocument& Document, int32 BufferView)
{
    if (BufferView < 0 || BufferView >= Document.BufferViews.Size())
    {
        return nullptr;
    }

    const FGLTFBufferView& View   = Document.BufferViews[BufferView];
    const FGLTFBuffer&     Buffer = Document.Buffers[View.Buffer];
    if (View.bMeshopt)
    {
        return View.bDecoded ? View.Decoded.Data() : nullptr;
    }

    if (!Buffer.bLoaded || !IsWithin(View.ByteOffset, View.ByteLength, Buffer.Data.Size()))
    {
        return nullptr;
    }

    return Buffer.Data.Data() + View.ByteOffset;
}

int32 GLTF::GetNumComponents(EGLTFType Type)
{
    static constexpr int32 Counts[] = { 1, 2, 3, 4, 4, 9, 16 };
    return Counts[static_cast<int32>(Type)];
}

bool GLTF::ReadFloats(const FGLTFDocument& Document, int32 AccessorIndex, int32 NumComponents, TArray<float>& OutValues, FString& OutError)
{
    const FGLTFAccessor& Accessor = Document.Accessors[AccessorIndex];
    OutValues.Clear();
    if (GetNumComponents(Accessor.Type) != NumComponents)
    {
        OutError = FString::Printf(TEXT("accessor %d has %d components where %d are read"), AccessorIndex, GetNumComponents(Accessor.Type), NumComponents);
        return false;
    }

    const int64 NumValues = static_cast<int64>(Accessor.Count) * NumComponents;
    if (NumValues > (Accessor.BufferView >= 0 ? INT32_MAX : MaxZeroValues))
    {
        OutError = FString::Printf(TEXT("accessor %d has %d elements of %d components, more than are read"), AccessorIndex, Accessor.Count, NumComponents);
        return false;
    }

    // Each element at its stride, which a view of none packs tightly; an accessor without a view is zeros
    const int64 ElementSize = GetElementSize(Accessor.Type, Accessor.ComponentType);
    if (Accessor.BufferView < 0)
    {
        OutValues.Reset(static_cast<int32>(NumValues), 0.0f);
    }
    else
    {
        const FGLTFBufferView& View   = Document.BufferViews[Accessor.BufferView];
        const uint8*           Bytes  = GetBufferViewData(Document, Accessor.BufferView);
        const int64            Stride = View.ByteStride > 0 ? View.ByteStride : ElementSize;
        if (!Bytes || (Accessor.Count > 0 && !IsWithin(Accessor.ByteOffset, (Accessor.Count - 1) * Stride + ElementSize, View.ByteLength)))
        {
            OutError = FString::Printf(TEXT("accessor %d runs past its buffer view, or the view's data isn't loaded"), AccessorIndex);
            return false;
        }

        OutValues.Resize(static_cast<int32>(NumValues));
        for (int32 Element = 0; Element < Accessor.Count; ++Element)
        {
            const uint8* Source = Bytes + Accessor.ByteOffset + Element * Stride;
            for (int32 Component = 0; Component < NumComponents; ++Component)
            {
                OutValues[Element * NumComponents + Component] = ReadComponent(Source + GetComponentOffset(Accessor.Type, Accessor.ComponentType, Component), Accessor.ComponentType, Accessor.bNormalized);
            }
        }
    }

    // Sparse values replace the elements their indices name, both tightly packed
    if (Accessor.bSparse)
    {
        const FGLTFSparse& Sparse    = Accessor.Sparse;
        const uint8*       Indices   = GetBufferViewData(Document, Sparse.IndicesBufferView);
        const uint8*       Values    = GetBufferViewData(Document, Sparse.ValuesBufferView);
        const int32        IndexSize = GetComponentSize(Sparse.IndicesComponentType);
        if (!Indices || !Values || !IsWithin(Sparse.IndicesByteOffset, static_cast<int64>(Sparse.Count) * IndexSize, Document.BufferViews[Sparse.IndicesBufferView].ByteLength) ||
            !IsWithin(Sparse.ValuesByteOffset, Sparse.Count * ElementSize, Document.BufferViews[Sparse.ValuesBufferView].ByteLength))
        {
            OutError = FString::Printf(TEXT("accessor %d's sparse values run past their buffer views"), AccessorIndex);
            return false;
        }

        for (int32 Entry = 0; Entry < Sparse.Count; ++Entry)
        {
            const uint32 Element = ReadIndex(Indices + Sparse.IndicesByteOffset + static_cast<int64>(Entry) * IndexSize, Sparse.IndicesComponentType);
            if (Element >= static_cast<uint32>(Accessor.Count))
            {
                OutError = FString::Printf(TEXT("accessor %d's sparse index %u is past its %d elements"), AccessorIndex, Element, Accessor.Count);
                return false;
            }

            const uint8* Source = Values + Sparse.ValuesByteOffset + Entry * ElementSize;
            for (int32 Component = 0; Component < NumComponents; ++Component)
            {
                OutValues[Element * NumComponents + Component] = ReadComponent(Source + GetComponentOffset(Accessor.Type, Accessor.ComponentType, Component), Accessor.ComponentType, Accessor.bNormalized);
            }
        }
    }

    return true;
}

bool GLTF::ReadIndices(const FGLTFDocument& Document, int32 AccessorIndex, TArray<uint32>& OutIndices, FString& OutError)
{
    const FGLTFAccessor& Accessor = Document.Accessors[AccessorIndex];
    const bool bUnsigned = Accessor.ComponentType == EGLTFComponentType::UnsignedByte || Accessor.ComponentType == EGLTFComponentType::UnsignedShort ||
                           Accessor.ComponentType == EGLTFComponentType::UnsignedInt;
    if (Accessor.Type != EGLTFType::Scalar || !bUnsigned || Accessor.bSparse || Accessor.BufferView < 0)
    {
        OutError = FString::Printf(TEXT("accessor %d isn't indices: unsigned integer scalars in a buffer view"), AccessorIndex);
        return false;
    }

    const FGLTFBufferView& View   = Document.BufferViews[Accessor.BufferView];
    const uint8*           Bytes  = GetBufferViewData(Document, Accessor.BufferView);
    const int64            Size   = GetComponentSize(Accessor.ComponentType);
    const int64            Stride = View.ByteStride > 0 ? View.ByteStride : Size;
    if (!Bytes || (Accessor.Count > 0 && !IsWithin(Accessor.ByteOffset, (Accessor.Count - 1) * Stride + Size, View.ByteLength)))
    {
        OutError = FString::Printf(TEXT("accessor %d runs past its buffer view, or the view's data isn't loaded"), AccessorIndex);
        return false;
    }

    OutIndices.Resize(Accessor.Count);
    for (int32 Index = 0; Index < Accessor.Count; ++Index)
    {
        OutIndices[Index] = ReadIndex(Bytes + Accessor.ByteOffset + Index * Stride, Accessor.ComponentType);
    }

    return true;
}
