#include "Core/Compression/LZ4.h"
#include "Core/Containers/StringConversion.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/BinaryReader.h"
#include "Core/Misc/FrameProfiler.h"
#include "FormatUSD/USDValues.h"

#include <limits>

// Crate files as OpenUSD 26.08 reads them, every version from 0.0.1 to 0.15.0: the sections and values of crateFile.cpp, the integers of
// integerCoding.cpp, TfFastCompression's LZ4 chunks and the spline data of Ts's binary.cpp (Apache 2.0 modified, Copyright Pixar, see
// LICENSE-OpenUSD.md)

static constexpr uint8  NEWEST_MINOR_VERSION      = 15;
static constexpr uint64 BOOT_STRAP_SIZE           = 88;
static constexpr uint64 SECTION_NAME_SIZE         = 16;
static constexpr uint64 SECTION_SIZE              = SECTION_NAME_SIZE + 16;
static constexpr uint64 IS_ARRAY_BIT              = 1ull << 63;
static constexpr uint64 IS_INLINED_BIT            = 1ull << 62;
static constexpr uint64 IS_COMPRESSED_BIT         = 1ull << 61;
static constexpr uint64 IS_ARRAY_EDIT_BIT         = 1ull << 60;
static constexpr uint64 PAYLOAD_MASK              = (1ull << 48) - 1;
static constexpr uint64 MIN_COMPRESSED_ARRAY_SIZE = 16;
static constexpr uint32 FIELD_SET_TERMINATOR      = ~0u;
static constexpr uint32 LEGACY_CONFIG_VARIABILITY = 2;
static constexpr int32  MAX_VALUE_DEPTH           = 64;
static constexpr uint64 MAX_DATA_BYTES            = static_cast<uint64>(std::numeric_limits<int32>::max());

// The most one byte of an LZ4 block can stand for, so a block that claims more than that is lying
static constexpr uint64 MAX_COMPRESSION_RATIO = 255;

// How many values past one for each byte of the file one field's value may hold, and all of them: values are found by their offsets, so a
// few that share others can stand for any number of them
static constexpr uint64 MAX_SHARED_FIELD_VALUES = 1ull << 20;
static constexpr uint64 MAX_SHARED_VALUES       = 1ull << 26;

// The characters all of a file's paths may have together, each path holding its parent's again
static constexpr uint64 MAX_PATH_CHARACTERS = 1ull << 31;

// The path tree's bits in versions before 0.4.0, and the list op header's
static constexpr uint8 PATH_HAS_CHILD_BIT    = 1 << 0;
static constexpr uint8 PATH_HAS_SIBLING_BIT  = 1 << 1;
static constexpr uint8 PATH_IS_PROPERTY_BIT  = 1 << 2;
static constexpr uint8 LIST_OP_IS_EXPLICIT_BIT = 1 << 0;

// A list op header's bit for each of its lists, in the order the lists follow it
static constexpr uint8 LIST_OP_PART_BITS[NUM_LIST_OP_PARTS] = { 1 << 1, 1 << 2, 1 << 5, 1 << 6, 1 << 3, 1 << 4 };
static constexpr EUSDListOpPart LIST_OP_PART_ORDER[NUM_LIST_OP_PARTS] = { EUSDListOpPart::Explicit, EUSDListOpPart::Added, EUSDListOpPart::Prepended, EUSDListOpPart::Appended, EUSDListOpPart::Deleted, EUSDListOpPart::Ordered };

// The fields that make up a layer, beside its metadata, and the types of value they hold
struct FCrateFieldType
{
    const CHAR_T* Name;
    EUSDValueType Type;
};

static constexpr FCrateFieldType STRUCTURE_FIELD_TYPES[] =
{
    { TEXT("specifier"), EUSDValueType::Specifier }, { TEXT("typeName"), EUSDValueType::Token }, { TEXT("custom"), EUSDValueType::Bool }, { TEXT("variability"), EUSDValueType::Variability },
    { TEXT("permission"), EUSDValueType::Permission }, { TEXT("primChildren"), EUSDValueType::TokenVector }, { TEXT("properties"), EUSDValueType::TokenVector },
    { TEXT("primOrder"), EUSDValueType::TokenVector }, { TEXT("propertyOrder"), EUSDValueType::TokenVector }, { TEXT("variantSetChildren"), EUSDValueType::TokenVector },
    { TEXT("variantChildren"), EUSDValueType::TokenVector }, { TEXT("connectionChildren"), EUSDValueType::PathVector }, { TEXT("targetChildren"), EUSDValueType::PathVector },
    { TEXT("connectionPaths"), EUSDValueType::PathListOp }, { TEXT("targetPaths"), EUSDValueType::PathListOp }, { TEXT("inheritPaths"), EUSDValueType::PathListOp },
    { TEXT("specializes"), EUSDValueType::PathListOp }, { TEXT("references"), EUSDValueType::ReferenceListOp }, { TEXT("payload"), EUSDValueType::PayloadListOp },
    { TEXT("variantSetNames"), EUSDValueType::StringListOp }, { TEXT("variantSelection"), EUSDValueType::VariantSelectionMap }, { TEXT("relocates"), EUSDValueType::Relocates },
    { TEXT("layerRelocates"), EUSDValueType::Relocates }, { TEXT("subLayerOffsets"), EUSDValueType::LayerOffsetVector }, { TEXT("timeSamples"), EUSDValueType::TimeSamples },
    { TEXT("spline"), EUSDValueType::Spline },
};

static EUSDValueType GetFieldType(const FString& Name)
{
    for (const FCrateFieldType& Field : STRUCTURE_FIELD_TYPES)
    {
        if (Name == Field.Name)
        {
            return Field.Type;
        }
    }

    return GetMetadataType(Name);
}

// Whether the names of a spec's children can stand in their paths
static bool HasValidNames(const FString& Field, const TArray<FString>& Names)
{
    const bool bPrims      = Field == TEXT("primChildren");
    const bool bProperties = Field == TEXT("properties");
    if (!bPrims && !bProperties && Field != TEXT("variantSetChildren") && Field != TEXT("variantChildren"))
    {
        return true;
    }

    for (const FString& Name : Names)
    {
        if (!(bPrims ? IsPrimName(Name) : (bProperties ? IsPropertyName(Name) : IsVariantName(Name))))
        {
            return false;
        }
    }

    return true;
}

enum class ECrateArrayEditOp : uint8
{
    /** @brief Numbered as VtArrayEditOps numbers them */
    WriteLiteral  = 0,
    WriteRef      = 1,
    InsertLiteral = 2,
    InsertRef     = 3,
    EraseRef      = 4,
    MinSize       = 5,
    MinSizeFill   = 6,
    SetSize       = 7,
    SetSizeFill   = 8,
    MaxSize       = 9,
};

struct FCrateSection
{
    char   Name[SECTION_NAME_SIZE] = {};
    uint64 Start = 0;
    uint64 Size  = 0;
};

struct FCrateField
{
    uint32 Token = 0;
    uint64 Rep   = 0;
};

struct FCrateSpec
{
    uint32 Path     = 0;
    uint32 FieldSet = 0;
    uint32 Type     = 0;
};

struct FCratePathTask
{
    uint64  Position = 0;
    FString Parent;
    int32   Depth    = 0;
};

static bool IsTypeWithArrays(EUSDValueType Type)
{
    return (Type >= EUSDValueType::Bool && Type <= EUSDValueType::Vec4i) || Type == EUSDValueType::TimeCode || Type == EUSDValueType::PathExpression;
}

static bool IsTextType(EUSDValueType Type)
{
    return Type == EUSDValueType::String || Type == EUSDValueType::Token || Type == EUSDValueType::AssetPath || Type == EUSDValueType::PathExpression;
}

// The scalars of 4 bytes or fewer, which a value's rep always holds itself
static bool IsAlwaysInlined(EUSDValueType Type)
{
    switch (Type)
    {
        case EUSDValueType::Bool: case EUSDValueType::UChar: case EUSDValueType::Int: case EUSDValueType::UInt: case EUSDValueType::Half:
        case EUSDValueType::Float: case EUSDValueType::Vec2h: case EUSDValueType::String: case EUSDValueType::Token: case EUSDValueType::AssetPath:
        case EUSDValueType::Specifier: case EUSDValueType::Permission: case EUSDValueType::Variability: case EUSDValueType::ValueBlock:
        case EUSDValueType::AnimationBlock:
            return true;

        default:
            return false;
    }
}

// A child path's text: a prim name after a slash, a property after a dot, and a variant selection or target as written
static FString AppendPathElement(const FString& Parent, const FString& Element, bool bProperty)
{
    if (Parent.IsEmpty())
    {
        return FString(TEXT("/"));
    }

    if (bProperty)
    {
        return Parent + TEXT(".") + Element;
    }

    if (Element.StartsWith(TEXT("{")) || Element.StartsWith(TEXT("[")) || Element.StartsWith(TEXT(".")) || Parent.EndsWith(TEXT("}")))
    {
        return Parent + Element;
    }

    return Parent == TEXT("/") ? Parent + Element : Parent + TEXT("/") + Element;
}

static const CHAR_T* GetExtrapolationName(uint8 Mode)
{
    static const CHAR_T* const Names[] = { TEXT("none"), TEXT("held"), TEXT("linear"), TEXT("sloped"), TEXT("loopRepeat"), TEXT("loopReset"), TEXT("loopOscillate") };
    return Mode < 7 ? Names[Mode] : nullptr;
}

static const CHAR_T* GetInterpolationName(uint8 Mode)
{
    static const CHAR_T* const Names[] = { TEXT("none"), TEXT("held"), TEXT("linear"), TEXT("curve") };
    return Mode < 4 ? Names[Mode] : nullptr;
}

static const CHAR_T* GetTangentAlgorithmName(uint8 Algorithm)
{
    static const CHAR_T* const Names[] = { TEXT("none"), TEXT("custom"), TEXT("autoEase") };
    return Algorithm < 3 ? Names[Algorithm] : nullptr;
}

static void AppendRealElement(EUSDValueType Type, double Value, TArray<uint8>& OutData)
{
    if (Type == EUSDValueType::Half)
    {
        AppendBytes(OutData, FFloat16(static_cast<float>(Value)).Encoded);
    }
    else if (Type == EUSDValueType::Float)
    {
        AppendBytes(OutData, static_cast<float>(Value));
    }
    else
    {
        AppendBytes(OutData, Value);
    }
}

static double ReadSplineValue(FBinaryReader& Reader, const FString& ValueType)
{
    if (ValueType == TEXT("float"))
    {
        return static_cast<double>(Reader.ReadFloat());
    }

    if (ValueType == TEXT("half"))
    {
        FFloat16 Half;
        Half.Encoded = Reader.ReadUInt16();
        return static_cast<double>(Half.GetFloat());
    }

    return Reader.ReadDouble();
}

// One element of an array as a value of its own, an array edit's literal
static FUSDValue GetElement(const FUSDValue& Array, int64 Index)
{
    FUSDValue Element = MakeValue(Array.Type);
    if (IsTextType(Array.Type))
    {
        Element.Strings.Add(Array.Strings[static_cast<int32>(Index)]);
    }
    else
    {
        const int32 ElementSize = USD::GetComponentSize(Array.Type) * USD::GetNumComponents(Array.Type);
        Element.Data.Append(Array.Data.Data() + Index * ElementSize, ElementSize);
    }

    return Element;
}

static int64 GetArrayLength(const FUSDValue& Array)
{
    return IsTextType(Array.Type) ? Array.Strings.Size() : USD::GetNumElements(Array);
}

class FCrateReader
{
public:
    FCrateReader(const uint8* InData, uint64 InSize)
        : Data(InData)
        , Size(InSize)
    {
    }

    bool Read(FUSDLayer& OutLayer, FString& OutError);

private:
    bool Fail(const FString& Message)
    {
        if (Error.IsEmpty())
        {
            Error = Message;
        }

        return false;
    }

    bool AtLeast(uint8 Minor, uint8 Patch = 0) const
    {
        return MinorVersion > Minor || (MinorVersion == Minor && PatchVersion >= Patch);
    }

    FBinaryReader ReaderAt(uint64 Offset) const
    {
        FBinaryReader Reader(Data, Size);
        Reader.Seek(Offset);
        return Reader;
    }

    // Whether a compressed block can hold what it says it does, asked before making room for that
    bool CheckCompressed(uint64 CompressedSize, uint64 OutputSize)
    {
        return OutputSize / MAX_COMPRESSION_RATIO <= CompressedSize || Fail(FString(TEXT("a compressed block claims more than it can hold")));
    }

    // TfFastCompression: one LZ4 block after a zero byte, or a count of chunks each after its 32-bit size
    bool Decompress(const uint8* Compressed, uint64 CompressedSize, uint8* Output, uint64 OutputSize, uint64& OutWritten)
    {
        OutWritten = 0;
        if (CompressedSize == 0)
        {
            return Fail(FString(TEXT("a compressed block is empty")));
        }

        const uint8 NumChunks = Compressed[0];
        uint64 Position = 1;
        if (NumChunks == 0)
        {
            return LZ4::DecompressBlock(Compressed + 1, CompressedSize - 1, Output, OutputSize, OutWritten) || Fail(FString(TEXT("an LZ4 block is damaged")));
        }

        for (uint8 Chunk = 0; Chunk < NumChunks; ++Chunk)
        {
            int32 ChunkSize = 0;
            if (Position + sizeof(int32) > CompressedSize)
            {
                return Fail(FString(TEXT("a compressed block's chunks are cut short")));
            }

            Memory::Memcpy(&ChunkSize, Compressed + Position, sizeof(int32));
            Position += sizeof(int32);
            uint64 ChunkWritten = 0;
            if (ChunkSize < 0 || Position + static_cast<uint64>(ChunkSize) > CompressedSize ||
                !LZ4::DecompressBlock(Compressed + Position, static_cast<uint64>(ChunkSize), Output + OutWritten, OutputSize - OutWritten, ChunkWritten))
            {
                return Fail(FString(TEXT("an LZ4 chunk is damaged")));
            }

            Position   += static_cast<uint64>(ChunkSize);
            OutWritten += ChunkWritten;
        }

        return true;
    }

    // A block whose uncompressed size the file gives
    bool DecompressWhole(const uint8* Compressed, uint64 CompressedSize, uint8* Output, uint64 OutputSize)
    {
        uint64 Written = 0;
        return Decompress(Compressed, CompressedSize, Output, OutputSize, Written) && (Written == OutputSize || Fail(FString(TEXT("a compressed block is cut short"))));
    }

    // Integers as Sdf_IntegerCompression writes them: compressed, then a common value, 2-bit codes and the differences they size
    template<typename IntType>
    bool ReadCompressedInts(FBinaryReader& Reader, TArray<IntType>& OutValues, uint64 Count)
    {
        using SignedType = std::make_signed_t<IntType>;
        using SmallType  = std::conditional_t<sizeof(IntType) == 4, int8, int16>;
        using MediumType = std::conditional_t<sizeof(IntType) == 4, int16, int32>;

        const uint64 CompressedSize = Reader.ReadUInt64();
        const uint8* Compressed     = Reader.ReadView(CompressedSize);
        if (!Compressed || Count > MAX_DATA_BYTES / sizeof(IntType))
        {
            return Fail(FString(TEXT("compressed integers run past the end of the file")));
        }

        OutValues.Reset();
        if (Count == 0)
        {
            return true;
        }

        // The common value and the codes are always there, and the differences take a full integer each at the most
        const uint64 SmallestSize = sizeof(IntType) + (Count * 2 + 7) / 8;
        const uint64 LargestSize  = SmallestSize + Count * sizeof(IntType);
        if (!CheckCompressed(CompressedSize, SmallestSize))
        {
            return false;
        }

        TArray64<uint8> Encoded;
        Encoded.Resize(static_cast<int64>(Math::Min(LargestSize, CompressedSize * MAX_COMPRESSION_RATIO)));
        uint64 Written = 0;
        if (!Decompress(Compressed, CompressedSize, Encoded.Data(), static_cast<uint64>(Encoded.Size()), Written))
        {
            return false;
        }

        if (Written < SmallestSize)
        {
            return Fail(FString(TEXT("compressed integers are cut short")));
        }

        OutValues.Resize(static_cast<int32>(Count));
        SignedType Common = 0;
        Memory::Memcpy(&Common, Encoded.Data(), sizeof(IntType));
        const uint8* Codes      = Encoded.Data() + sizeof(IntType);
        const uint8* Numbers    = Encoded.Data() + SmallestSize;
        const uint8* EncodedEnd = Encoded.Data() + Written;
        SignedType   Previous   = 0;
        for (uint64 Index = 0; Index < Count; ++Index)
        {
            const uint8 Code = (Codes[Index / 4] >> ((Index % 4) * 2)) & 3;
            const uint64 NumberSize = Code == 1 ? sizeof(SmallType) : (Code == 2 ? sizeof(MediumType) : (Code == 3 ? sizeof(IntType) : 0));
            if (NumberSize > static_cast<uint64>(EncodedEnd - Numbers))
            {
                return Fail(FString(TEXT("compressed integers are cut short")));
            }

            if (Code == 0)
            {
                Previous = static_cast<SignedType>(Previous + Common);
            }
            else if (Code == 1)
            {
                SmallType Difference = 0;
                Memory::Memcpy(&Difference, Numbers, sizeof(Difference));
                Previous = static_cast<SignedType>(Previous + Difference);
            }
            else if (Code == 2)
            {
                MediumType Difference = 0;
                Memory::Memcpy(&Difference, Numbers, sizeof(Difference));
                Previous = static_cast<SignedType>(Previous + Difference);
            }
            else
            {
                SignedType Difference = 0;
                Memory::Memcpy(&Difference, Numbers, sizeof(Difference));
                Previous = static_cast<SignedType>(Previous + Difference);
            }

            Numbers += NumberSize;
            OutValues[static_cast<int32>(Index)] = static_cast<IntType>(Previous);
        }

        return true;
    }

    bool ReadBootStrap()
    {
        if (Size < BOOT_STRAP_SIZE || Memory::Memcmp(Data, "PXR-USDC", 8) != 0)
        {
            return Fail(FString(TEXT("it doesn't start with PXR-USDC")));
        }

        const uint8 Major = Data[8];
        MinorVersion = Data[9];
        PatchVersion = Data[10];
        if (Major != 0 || MinorVersion > NEWEST_MINOR_VERSION)
        {
            return Fail(FString::Printf(TEXT("it's crate version %u.%u.%u, newer than 0.%u.0, the newest this reader knows"), Major, MinorVersion, PatchVersion, NEWEST_MINOR_VERSION));
        }

        FBinaryReader Reader = ReaderAt(16);
        const uint64 TableOffset = Reader.ReadUInt64();
        if (TableOffset >= Size)
        {
            return Fail(FString(TEXT("its table of contents is past the end of the file")));
        }

        Reader.Seek(TableOffset);
        const uint64 NumSections = Reader.ReadUInt64();
        if (NumSections > Reader.GetRemaining() / SECTION_SIZE)
        {
            return Fail(FString(TEXT("its table of contents is cut short")));
        }

        for (uint64 Index = 0; Index < NumSections; ++Index)
        {
            FCrateSection& Section = Sections.Emplace();
            Reader.ReadBytes(Section.Name, SECTION_NAME_SIZE);
            Section.Name[SECTION_NAME_SIZE - 1] = '\0';
            Section.Start = Reader.ReadUInt64();
            Section.Size  = Reader.ReadUInt64();
            if (Section.Start > Size || Section.Size > Size - Section.Start)
            {
                return Fail(FString::Printf(TEXT("its %s section is past the end of the file"), StringCast<CHAR_T>(Section.Name).Get()));
            }
        }

        return !Reader.HasError() || Fail(FString(TEXT("its table of contents is cut short")));
    }

    const FCrateSection* FindSection(const char* Name) const
    {
        for (const FCrateSection& Section : Sections)
        {
            if (std::strcmp(Section.Name, Name) == 0)
            {
                return &Section;
            }
        }

        return nullptr;
    }

    bool ReadTokens()
    {
        const FCrateSection* Section = FindSection("TOKENS");
        if (!Section)
        {
            return true;
        }

        FBinaryReader Reader = ReaderAt(Section->Start);
        const uint64 NumTokens = Reader.ReadUInt64();
        TArray<uint8> Characters;
        if (!AtLeast(4))
        {
            const uint64 NumBytes = Reader.ReadUInt64();
            const uint8* Bytes    = Reader.ReadView(NumBytes);
            if (!Bytes || NumBytes > MAX_DATA_BYTES)
            {
                return Fail(FString(TEXT("its tokens are cut short")));
            }

            Characters.Append(Bytes, static_cast<int32>(NumBytes));
        }
        else
        {
            const uint64 UncompressedSize = Reader.ReadUInt64();
            const uint64 CompressedSize   = Reader.ReadUInt64();
            const uint8* Compressed       = Reader.ReadView(CompressedSize);
            if (!Compressed || UncompressedSize > MAX_DATA_BYTES)
            {
                return Fail(FString(TEXT("its tokens are cut short")));
            }

            if (!CheckCompressed(CompressedSize, UncompressedSize))
            {
                return false;
            }

            Characters.Resize(static_cast<int32>(UncompressedSize));
            if (!DecompressWhole(Compressed, CompressedSize, Characters.Data(), UncompressedSize))
            {
                return false;
            }
        }

        if (!Characters.IsEmpty())
        {
            Characters.Last() = 0;
        }

        int32 Start = 0;
        for (uint64 Index = 0; Index < NumTokens; ++Index)
        {
            if (Start >= Characters.Size())
            {
                return Fail(FString::Printf(TEXT("it names %llu tokens but holds %llu"), NumTokens, Index));
            }

            int32 Length = 0;
            while (Characters[Start + Length] != 0)
            {
                ++Length;
            }

            Tokens.Add(StringCast<CHAR_T>(reinterpret_cast<const char*>(Characters.Data() + Start), Length).ToString());
            Start += Length + 1;
        }

        return true;
    }

    bool ReadIndexes(const char* SectionName, TArray<uint32>& OutIndexes, bool bCompressedSince04)
    {
        const FCrateSection* Section = FindSection(SectionName);
        if (!Section)
        {
            return true;
        }

        FBinaryReader Reader = ReaderAt(Section->Start);
        const uint64 Count = Reader.ReadUInt64();
        if (bCompressedSince04 && AtLeast(4))
        {
            return ReadCompressedInts(Reader, OutIndexes, Count);
        }

        if (Count > Reader.GetRemaining() / sizeof(uint32))
        {
            return Fail(FString::Printf(TEXT("its %s section is cut short"), StringCast<CHAR_T>(SectionName).Get()));
        }

        OutIndexes.Resize(static_cast<int32>(Count));
        Reader.ReadBytes(OutIndexes.Data(), Count * sizeof(uint32));
        return true;
    }

    bool ReadFields()
    {
        const FCrateSection* Section = FindSection("FIELDS");
        if (!Section)
        {
            return true;
        }

        FBinaryReader Reader = ReaderAt(Section->Start);
        const uint64 Count = Reader.ReadUInt64();
        if (!AtLeast(4))
        {
            if (Count > Reader.GetRemaining() / 16)
            {
                return Fail(FString(TEXT("its fields are cut short")));
            }

            for (uint64 Index = 0; Index < Count; ++Index)
            {
                FCrateField& Field = Fields.Emplace();
                Reader.Skip(4);
                Field.Token = Reader.ReadUInt32();
                Field.Rep   = Reader.ReadUInt64();
            }

            return true;
        }

        TArray<uint32> TokenIndexes;
        if (!ReadCompressedInts(Reader, TokenIndexes, Count))
        {
            return false;
        }

        const uint64 RepsSize   = Reader.ReadUInt64();
        const uint8* Compressed = Reader.ReadView(RepsSize);
        if (!Compressed || Count > MAX_DATA_BYTES / sizeof(uint64))
        {
            return Fail(FString(TEXT("its fields are cut short")));
        }

        if (!CheckCompressed(RepsSize, Count * sizeof(uint64)))
        {
            return false;
        }

        TArray<uint64> Reps;
        Reps.Resize(static_cast<int32>(Count));
        if (Count > 0 && !DecompressWhole(Compressed, RepsSize, reinterpret_cast<uint8*>(Reps.Data()), Count * sizeof(uint64)))
        {
            return false;
        }

        for (uint64 Index = 0; Index < Count; ++Index)
        {
            FCrateField& Field = Fields.Emplace();
            Field.Token = TokenIndexes[static_cast<int32>(Index)];
            Field.Rep   = Reps[static_cast<int32>(Index)];
        }

        return true;
    }

    // Each path once: a tree that comes back to one it has read would otherwise never end
    bool SetPath(uint32 Index, uint32 Token, bool bProperty, const FString& Parent, int32 Depth)
    {
        if (Index >= static_cast<uint32>(Paths.Size()) || (!Parent.IsEmpty() && Token >= static_cast<uint32>(Tokens.Size())))
        {
            return Fail(FString(TEXT("its path tree names a path or token that isn't there")));
        }

        if (!Paths[Index].IsEmpty())
        {
            return Fail(FString::Printf(TEXT("its path tree comes to %s twice"), *Paths[Index]));
        }

        if (Depth > MAX_PATH_DEPTH)
        {
            return Fail(FString::Printf(TEXT("its paths are more than %d elements deep"), MAX_PATH_DEPTH));
        }

        NumPathCharacters += static_cast<uint64>(Parent.Length()) + (Parent.IsEmpty() ? 1 : static_cast<uint64>(Tokens[Token].Length()) + 1);
        if (NumPathCharacters > MAX_PATH_CHARACTERS)
        {
            return Fail(FString(TEXT("its paths are longer than this reader holds")));
        }

        FString Path = AppendPathElement(Parent, Parent.IsEmpty() ? FString() : Tokens[Token], bProperty);
        if (!IsValidPath(Path))
        {
            return Fail(FString::Printf(TEXT("%s isn't a path"), *Path));
        }

        Paths[Index] = ::Move(Path);
        return true;
    }

    // The path tree before 0.4.0: a header per path, depth first, with the offset of a sibling after a path that has both a child and one
    bool ReadPathTree(uint64 Start)
    {
        const uint64 HeaderSize = AtLeast(1) ? 12 : 16;
        TArray<FCratePathTask> Tasks;
        Tasks.Add({ Start, FString(), 0 });
        while (!Tasks.IsEmpty())
        {
            FCratePathTask Task = Tasks.Last();
            Tasks.Pop();
            FBinaryReader Reader = ReaderAt(Task.Position);
            FString Parent = Task.Parent;
            int32   Depth  = Task.Depth;
            bool bHasChild   = false;
            bool bHasSibling = false;
            do
            {
                if (!AtLeast(1))
                {
                    Reader.Skip(4);
                }

                const uint32 Index = Reader.ReadUInt32();
                const uint32 Token = Reader.ReadUInt32();
                const uint8  Bits  = Reader.ReadUInt8();
                Reader.Skip(3);
                if (Reader.HasError() || !SetPath(Index, Token, (Bits & PATH_IS_PROPERTY_BIT) != 0, Parent, Depth))
                {
                    return Fail(FString(TEXT("its path tree is cut short")));
                }

                bHasChild   = (Bits & PATH_HAS_CHILD_BIT) != 0;
                bHasSibling = (Bits & PATH_HAS_SIBLING_BIT) != 0;
                if (bHasChild)
                {
                    if (bHasSibling)
                    {
                        const int64 SiblingOffset = Reader.ReadInt64();
                        if (SiblingOffset < 0 || static_cast<uint64>(SiblingOffset) + HeaderSize > Size)
                        {
                            return Fail(FString(TEXT("its path tree points past the end of the file")));
                        }

                        Tasks.Add({ static_cast<uint64>(SiblingOffset), Parent, Depth });
                    }

                    Parent = Paths[Index];
                    ++Depth;
                }
            }
            while (bHasChild || bHasSibling);
        }

        return true;
    }

    // The path tree from 0.4.0: each path's index, its element's token (negative for a property) and a jump to its sibling
    bool ReadCompressedPaths(FBinaryReader& Reader, uint64 NumPaths)
    {
        const uint64 Count = Reader.ReadUInt64();
        TArray<uint32> PathIndexes;
        TArray<int32>  ElementTokens;
        TArray<int32>  Jumps;
        if (!ReadCompressedInts(Reader, PathIndexes, Count) || !ReadCompressedInts(Reader, ElementTokens, Count) || !ReadCompressedInts(Reader, Jumps, Count))
        {
            return false;
        }

        // A path takes no more than a few bits here, so the tree is what bounds how many there can be
        if (NumPaths > Math::Max(Count, Size))
        {
            return Fail(FString(TEXT("it names more paths than its path tree has")));
        }

        Paths.Resize(static_cast<int32>(NumPaths));
        TArray<FCratePathTask> Tasks;
        if (Count > 0)
        {
            Tasks.Add({ 0, FString(), 0 });
        }

        while (!Tasks.IsEmpty())
        {
            FCratePathTask Task = Tasks.Last();
            Tasks.Pop();
            uint64  Current = Task.Position;
            FString Parent  = Task.Parent;
            int32   Depth   = Task.Depth;
            bool bHasChild   = false;
            bool bHasSibling = false;
            do
            {
                if (Current >= Count)
                {
                    return Fail(FString(TEXT("its path tree jumps past its paths")));
                }

                const uint64 This  = Current++;
                const int32  Token = ElementTokens[static_cast<int32>(This)];
                const int32  Jump  = Jumps[static_cast<int32>(This)];
                if (!SetPath(PathIndexes[static_cast<int32>(This)], static_cast<uint32>(Token < 0 ? -static_cast<int64>(Token) : Token), Token < 0, Parent, Depth))
                {
                    return false;
                }

                bHasChild   = Jump > 0 || Jump == -1;
                bHasSibling = Jump >= 0;
                if (bHasChild)
                {
                    if (bHasSibling)
                    {
                        Tasks.Add({ This + static_cast<uint64>(Jump), Parent, Depth });
                    }

                    Parent = Paths[static_cast<int32>(PathIndexes[static_cast<int32>(This)])];
                    ++Depth;
                }
            }
            while (bHasChild || bHasSibling);
        }

        return true;
    }

    bool ReadPaths()
    {
        const FCrateSection* Section = FindSection("PATHS");
        if (!Section)
        {
            return true;
        }

        FBinaryReader Reader = ReaderAt(Section->Start);
        const uint64 Count = Reader.ReadUInt64();
        if (Count > MAX_DATA_BYTES || (!AtLeast(4) && Count > Size))
        {
            return Fail(FString(TEXT("it names more paths than its bytes could hold")));
        }

        if (AtLeast(4))
        {
            return ReadCompressedPaths(Reader, Count);
        }

        Paths.Resize(static_cast<int32>(Count));
        return ReadPathTree(Reader.Tell());
    }

    bool ReadSpecs()
    {
        const FCrateSection* Section = FindSection("SPECS");
        if (!Section)
        {
            return true;
        }

        FBinaryReader Reader = ReaderAt(Section->Start);
        const uint64 Count = Reader.ReadUInt64();
        if (AtLeast(4))
        {
            TArray<uint32> PathIndexes;
            TArray<uint32> FieldSetIndexes;
            TArray<uint32> Types;
            if (!ReadCompressedInts(Reader, PathIndexes, Count) || !ReadCompressedInts(Reader, FieldSetIndexes, Count) || !ReadCompressedInts(Reader, Types, Count))
            {
                return false;
            }

            for (uint64 Index = 0; Index < Count; ++Index)
            {
                Specs.Add({ PathIndexes[static_cast<int32>(Index)], FieldSetIndexes[static_cast<int32>(Index)], Types[static_cast<int32>(Index)] });
            }

            return true;
        }

        const uint64 SpecSize = AtLeast(1) ? 12 : 16;
        if (Count > Reader.GetRemaining() / SpecSize)
        {
            return Fail(FString(TEXT("its specs are cut short")));
        }

        for (uint64 Index = 0; Index < Count; ++Index)
        {
            if (!AtLeast(1))
            {
                Reader.Skip(4);
            }

            FCrateSpec& Spec = Specs.Emplace();
            Spec.Path     = Reader.ReadUInt32();
            Spec.FieldSet = Reader.ReadUInt32();
            Spec.Type     = Reader.ReadUInt32();
        }

        return true;
    }

    bool GetToken(uint32 Index, FString& OutText)
    {
        if (Index >= static_cast<uint32>(Tokens.Size()))
        {
            return Fail(FString::Printf(TEXT("a value names token %u of %d"), Index, Tokens.Size()));
        }

        OutText = Tokens[Index];
        return true;
    }

    bool GetString(uint32 Index, FString& OutText)
    {
        if (Index >= static_cast<uint32>(Strings.Size()))
        {
            return Fail(FString::Printf(TEXT("a value names string %u of %d"), Index, Strings.Size()));
        }

        return GetToken(Strings[Index], OutText);
    }

    bool GetPath(uint32 Index, FString& OutText)
    {
        if (Index >= static_cast<uint32>(Paths.Size()))
        {
            return Fail(FString::Printf(TEXT("a value names path %u of %d"), Index, Paths.Size()));
        }

        OutText = Paths[Index];
        return true;
    }

    // One text element of a value, by the index its type stores: a string's, a token's, a path's, or an asset path's token, or its string
    // inside arrays, as OpenUSD writes them
    bool ReadTextElement(FBinaryReader& Reader, EUSDValueType Type, bool bInArray, FString& OutText)
    {
        const uint32 Index = Reader.ReadUInt32();
        if (Reader.HasError())
        {
            return Fail(FString(TEXT("a value is cut short")));
        }

        if (Type == EUSDValueType::Token || (Type == EUSDValueType::AssetPath && !bInArray))
        {
            return GetToken(Index, OutText);
        }

        return Type == EUSDValueType::Path ? GetPath(Index, OutText) : GetString(Index, OutText);
    }

    bool CheckCount(FBinaryReader& Reader, uint64 Count, uint64 ElementSize)
    {
        if (Count > Reader.GetRemaining() / (ElementSize == 0 ? 1 : ElementSize) || Count * ElementSize > MAX_DATA_BYTES)
        {
            return Fail(FString(TEXT("a value's elements run past the end of the file")));
        }

        return true;
    }

    // An array of numbers as _ReadPossiblyCompressedArray reads them: integers compressed from 0.5.0 and floating point values as integers
    // or a lookup table from 0.6.0, when there are 16 or more of them
    bool ReadNumericArray(FBinaryReader& Reader, uint64 Rep, EUSDValueType Type, FUSDValue& OutValue)
    {
        const uint64 Count       = AtLeast(7) ? Reader.ReadUInt64() : Reader.ReadUInt32();
        const int32  ElementSize = USD::GetComponentSize(Type) * USD::GetNumComponents(Type);
        const bool   bInteger    = Type == EUSDValueType::Int || Type == EUSDValueType::UInt || Type == EUSDValueType::Int64 || Type == EUSDValueType::UInt64;
        const bool   bReal       = Type == EUSDValueType::Half || Type == EUSDValueType::Float || Type == EUSDValueType::Double;
        const bool   bCompressed = (Rep & IS_COMPRESSED_BIT) != 0 && ((bInteger && AtLeast(5)) || (bReal && AtLeast(6))) && Count >= MIN_COMPRESSED_ARRAY_SIZE;
        if (Count > MAX_DATA_BYTES / static_cast<uint64>(ElementSize))
        {
            return Fail(FString(TEXT("an array is larger than this reader holds")));
        }

        if (!bCompressed)
        {
            if (!CheckCount(Reader, Count, static_cast<uint64>(ElementSize)))
            {
                return false;
            }

            OutValue.Data.Resize(static_cast<int32>(Count) * ElementSize);
            Reader.ReadBytes(OutValue.Data.Data(), Count * ElementSize);
            return true;
        }

        if (bInteger)
        {
            if (ElementSize == 4)
            {
                TArray<uint32> Values;
                if (!ReadCompressedInts(Reader, Values, Count))
                {
                    return false;
                }

                OutValue.Data.Append(reinterpret_cast<const uint8*>(Values.Data()), Values.Size() * 4);
                return true;
            }

            TArray<uint64> Values;
            if (!ReadCompressedInts(Reader, Values, Count))
            {
                return false;
            }

            OutValue.Data.Append(reinterpret_cast<const uint8*>(Values.Data()), Values.Size() * 8);
            return true;
        }

        const int8 Code = Reader.ReadInt8();
        if (Code == 'i')
        {
            TArray<int32> Values;
            if (!ReadCompressedInts(Reader, Values, Count))
            {
                return false;
            }

            for (int32 Value : Values)
            {
                AppendRealElement(Type, static_cast<double>(Value), OutValue.Data);
            }

            return true;
        }

        if (Code == 't')
        {
            const uint32 TableSize = Reader.ReadUInt32();
            if (!CheckCount(Reader, TableSize, static_cast<uint64>(ElementSize)))
            {
                return false;
            }

            TArray<uint8> Table;
            Table.Resize(static_cast<int32>(TableSize) * ElementSize);
            Reader.ReadBytes(Table.Data(), static_cast<uint64>(TableSize) * ElementSize);
            TArray<uint32> Indexes;
            if (!ReadCompressedInts(Reader, Indexes, Count))
            {
                return false;
            }

            OutValue.Data.Resize(static_cast<int32>(Count) * ElementSize);
            for (int32 Index = 0; Index < Indexes.Size(); ++Index)
            {
                if (Indexes[Index] >= TableSize)
                {
                    return Fail(FString(TEXT("a compressed array looks past its table")));
                }

                Memory::Memcpy(OutValue.Data.Data() + Index * ElementSize, Table.Data() + Indexes[Index] * ElementSize, ElementSize);
            }

            return true;
        }

        return Fail(FString::Printf(TEXT("a compressed array has the unknown code %d"), Code));
    }

    bool ReadArray(uint64 Rep, EUSDValueType Type, FUSDValue& OutValue)
    {
        OutValue = MakeValue(Type, true);
        const uint64 Payload = Rep & PAYLOAD_MASK;
        if (Payload == 0)
        {
            return true;
        }

        FBinaryReader Reader = ReaderAt(Payload);
        if (!AtLeast(5))
        {
            Reader.ReadUInt32();
        }

        if (!IsTextType(Type))
        {
            return ReadNumericArray(Reader, Rep, Type, OutValue) && (!Reader.HasError() || Fail(FString(TEXT("an array is cut short"))));
        }

        const uint64 Count = AtLeast(7) ? Reader.ReadUInt64() : Reader.ReadUInt32();
        if (!CheckCount(Reader, Count, sizeof(uint32)))
        {
            return false;
        }

        for (uint64 Index = 0; Index < Count; ++Index)
        {
            FString Text;
            if (!ReadTextElement(Reader, Type, true, Text))
            {
                return false;
            }

            OutValue.Strings.Add(::Move(Text));
        }

        return true;
    }

    // A scalar held in its rep: always for those of 4 bytes or fewer, and otherwise when it fits, as Sdf_CrateValueInliners encodes them
    bool ReadInlined(uint64 Rep, EUSDValueType Type, FUSDValue& OutValue)
    {
        const uint32 Bits = static_cast<uint32>(Rep & 0xFFFFFFFFull);
        OutValue = MakeValue(Type);
        switch (Type)
        {
            case EUSDValueType::String:
                OutValue.Strings.Add(FString());
                return GetString(Bits, OutValue.Strings[0]);

            case EUSDValueType::Token:
            case EUSDValueType::AssetPath:
                OutValue.Strings.Add(FString());
                return GetToken(Bits, OutValue.Strings[0]);

            case EUSDValueType::Variability:
                OutValue.Data.Add(static_cast<uint8>(Bits == LEGACY_CONFIG_VARIABILITY ? static_cast<uint32>(EUSDVariability::Uniform) : Bits));
                return true;

            case EUSDValueType::Specifier:
            case EUSDValueType::Permission:
            case EUSDValueType::Bool:
            case EUSDValueType::UChar:
                OutValue.Data.Add(static_cast<uint8>(Bits));
                return true;

            case EUSDValueType::ValueBlock:
            case EUSDValueType::AnimationBlock:
                return true;

            case EUSDValueType::Half:
                AppendBytes(OutValue.Data, static_cast<uint16>(Bits));
                return true;

            case EUSDValueType::Int:
            case EUSDValueType::UInt:
            case EUSDValueType::Float:
            case EUSDValueType::Vec2h:
                AppendBytes(OutValue.Data, Bits);
                return true;

            case EUSDValueType::Double:
            case EUSDValueType::TimeCode:
            {
                float Value = 0.0f;
                Memory::Memcpy(&Value, &Bits, sizeof(float));
                AppendBytes(OutValue.Data, static_cast<double>(Value));
                return true;
            }

            case EUSDValueType::Int64:
                AppendBytes(OutValue.Data, static_cast<int64>(static_cast<int32>(Bits)));
                return true;

            case EUSDValueType::UInt64:
                AppendBytes(OutValue.Data, static_cast<uint64>(Bits));
                return true;

            case EUSDValueType::Dictionary:
                GetChildren(OutValue);
                return true;

            case EUSDValueType::Matrix2d:
            case EUSDValueType::Matrix3d:
            case EUSDValueType::Matrix4d:
            {
                const int32 Rows = Type == EUSDValueType::Matrix2d ? 2 : (Type == EUSDValueType::Matrix3d ? 3 : 4);
                for (int32 Row = 0; Row < Rows; ++Row)
                {
                    for (int32 Column = 0; Column < Rows; ++Column)
                    {
                        const int8 Diagonal = static_cast<int8>((Bits >> (Row * 8)) & 0xFF);
                        AppendBytes(OutValue.Data, Row == Column ? static_cast<double>(Diagonal) : 0.0);
                    }
                }

                return true;
            }

            default:
                break;
        }

        // Vectors, each component a signed byte
        const int32 Components = USD::GetNumComponents(Type);
        if (Components < 2 || Components > 4 || Type == EUSDValueType::Quatd || Type == EUSDValueType::Quatf || Type == EUSDValueType::Quath)
        {
            return Fail(FString::Printf(TEXT("a value of crate type %u is inlined, which OpenUSD never does"), static_cast<uint32>(Type)));
        }

        for (int32 Component = 0; Component < Components; ++Component)
        {
            const int8 Value = static_cast<int8>((Bits >> (Component * 8)) & 0xFF);
            switch (USD::GetComponentSize(Type))
            {
                case 2: AppendBytes(OutValue.Data, FFloat16(static_cast<float>(Value)).Encoded); break;
                case 8: AppendBytes(OutValue.Data, static_cast<double>(Value)); break;
                default:
                    if (Type == EUSDValueType::Vec2i || Type == EUSDValueType::Vec3i || Type == EUSDValueType::Vec4i)
                    {
                        AppendBytes(OutValue.Data, static_cast<int32>(Value));
                    }
                    else
                    {
                        AppendBytes(OutValue.Data, static_cast<float>(Value));
                    }

                    break;
            }
        }

        return true;
    }

    // A value written where another points, as Read<VtValue> reads one: an offset to its rep, which is unpacked where it points
    bool ReadNestedValue(FBinaryReader& Reader, FUSDValue& OutValue, int32 Depth)
    {
        const uint64 Start  = Reader.Tell();
        const int64  Offset = Reader.ReadInt64();
        if (Reader.HasError() || Offset < 0 || !Reader.Seek(Start + static_cast<uint64>(Offset)))
        {
            return Fail(FString(TEXT("a nested value points past the end of the file")));
        }

        const uint64 Rep = Reader.ReadUInt64();
        return !Reader.HasError() ? UnpackValue(Rep, OutValue, Depth + 1) : Fail(FString(TEXT("a nested value is cut short")));
    }

    bool ReadDictionary(FBinaryReader& Reader, FUSDValue& OutValue, int32 Depth)
    {
        OutValue = MakeValue(EUSDValueType::Dictionary);
        TArray<FUSDValue>& Values = GetChildren(OutValue);
        const uint64 Count = Reader.ReadUInt64();
        if (!CheckCount(Reader, Count, 12))
        {
            return false;
        }

        for (uint64 Index = 0; Index < Count; ++Index)
        {
            FString   Key;
            FUSDValue Value;
            if (!ReadTextElement(Reader, EUSDValueType::String, false, Key) || !ReadNestedValue(Reader, Value, Depth))
            {
                return false;
            }

            const int32 Existing = OutValue.Strings.Find(Key);
            if (Existing >= 0)
            {
                Values[Existing] = ::Move(Value);
            }
            else
            {
                OutValue.Strings.Add(::Move(Key));
                Values.Add(::Move(Value));
            }
        }

        return true;
    }

    bool ReadLayerOffset(FBinaryReader& Reader, TArray<uint8>& OutData)
    {
        AppendBytes(OutData, Reader.ReadDouble());
        AppendBytes(OutData, Reader.ReadDouble());
        return !Reader.HasError() || Fail(FString(TEXT("a layer offset is cut short")));
    }

    // A reference or payload: its asset path, prim path, layer offset (a payload's from 0.8.0) and a reference's custom data
    bool ReadReference(FBinaryReader& Reader, EUSDValueType Type, FUSDValue& OutValue, int32 Depth)
    {
        OutValue = MakeValue(Type);
        FString Asset;
        FString Prim;
        if (!ReadTextElement(Reader, EUSDValueType::String, false, Asset) || !ReadTextElement(Reader, EUSDValueType::Path, false, Prim))
        {
            return false;
        }

        OutValue.Strings = { ::Move(Asset), ::Move(Prim) };
        if (Type == EUSDValueType::Payload && !AtLeast(8))
        {
            AppendBytes(OutValue.Data, 0.0);
            AppendBytes(OutValue.Data, 1.0);
            return true;
        }

        if (!ReadLayerOffset(Reader, OutValue.Data))
        {
            return false;
        }

        if (Type == EUSDValueType::Reference)
        {
            FUSDValue CustomData;
            if (!ReadDictionary(Reader, CustomData, Depth))
            {
                return false;
            }

            GetChildren(OutValue).Add(::Move(CustomData));
        }

        return true;
    }

    // One list item in its type: text by index, numbers as stored, references and payloads, and unregistered values nested
    bool ReadListItem(FBinaryReader& Reader, EUSDValueType ItemType, FUSDValue& InOutItems, int32 Depth)
    {
        switch (ItemType)
        {
            case EUSDValueType::Token:
            case EUSDValueType::String:
            case EUSDValueType::Path:
            {
                FString Text;
                if (!ReadTextElement(Reader, ItemType, false, Text))
                {
                    return false;
                }

                InOutItems.Strings.Add(::Move(Text));
                return true;
            }

            case EUSDValueType::Int:
            case EUSDValueType::UInt:
                AppendBytes(InOutItems.Data, Reader.ReadUInt32());
                return !Reader.HasError() || Fail(FString(TEXT("a list is cut short")));

            case EUSDValueType::Int64:
            case EUSDValueType::UInt64:
                AppendBytes(InOutItems.Data, Reader.ReadUInt64());
                return !Reader.HasError() || Fail(FString(TEXT("a list is cut short")));

            case EUSDValueType::Reference:
            case EUSDValueType::Payload:
            {
                FUSDValue Item;
                if (!ReadReference(Reader, ItemType, Item, Depth))
                {
                    return false;
                }

                GetChildren(InOutItems).Add(::Move(Item));
                return true;
            }

            default:
            {
                FUSDValue Item;
                if (!ReadNestedValue(Reader, Item, Depth))
                {
                    return false;
                }

                GetChildren(InOutItems).Add(::Move(Item));
                return true;
            }
        }
    }

    bool ReadListOp(FBinaryReader& Reader, EUSDValueType Type, FUSDValue& OutValue, int32 Depth)
    {
        OutValue = MakeListOp(Type);
        const uint8 Header = Reader.ReadUInt8();
        OutValue.Data[0] = (Header & LIST_OP_IS_EXPLICIT_BIT) != 0 ? 1 : 0;
        for (int32 Index = 0; Index < NUM_LIST_OP_PARTS; ++Index)
        {
            if ((Header & LIST_OP_PART_BITS[Index]) == 0)
            {
                continue;
            }

            FUSDValue& Items = (*OutValue.Children)[static_cast<int32>(LIST_OP_PART_ORDER[Index])];
            const uint64 Count = Reader.ReadUInt64();
            if (!CheckCount(Reader, Count, 1))
            {
                return false;
            }

            for (uint64 Item = 0; Item < Count; ++Item)
            {
                if (!ReadListItem(Reader, GetListOpItemType(Type), Items, Depth))
                {
                    return false;
                }
            }
        }

        return !Reader.HasError() || Fail(FString(TEXT("a list op is cut short")));
    }

    bool ReadTimeSamples(FBinaryReader& Reader, FUSDValue& OutValue, int32 Depth)
    {
        OutValue = MakeValue(EUSDValueType::TimeSamples);
        TArray<FUSDValue>& Values = GetChildren(OutValue);
        FUSDValue Times;
        if (!ReadNestedValue(Reader, Times, Depth) || (Times.Type != EUSDValueType::DoubleVector && !(Times.Type == EUSDValueType::Double && Times.bArray)))
        {
            return Fail(FString(TEXT("a time sample map's times aren't doubles")));
        }

        const uint64 Start  = Reader.Tell();
        const int64  Offset = Reader.ReadInt64();
        if (Reader.HasError() || Offset < 0 || !Reader.Seek(Start + static_cast<uint64>(Offset)))
        {
            return Fail(FString(TEXT("a time sample map's values are past the end of the file")));
        }

        const uint64 Count = Reader.ReadUInt64();
        if (!CheckCount(Reader, Count, sizeof(uint64)) || Count * sizeof(double) != static_cast<uint64>(Times.Data.Size()))
        {
            return Fail(FString(TEXT("a time sample map has different numbers of times and values")));
        }

        OutValue.Data = ::Move(Times.Data);
        for (uint64 Index = 0; Index < Count; ++Index)
        {
            FUSDValue Value;
            if (!UnpackValue(Reader.ReadUInt64(), Value, Depth + 1))
            {
                return false;
            }

            Values.Add(::Move(Value));
        }

        return true;
    }

    // A spline as Ts_BinaryDataAccess writes one, versions 1 to 3, then its knots' custom data by time
    bool ReadSpline(FBinaryReader& Reader, FUSDValue& OutValue, int32 Depth)
    {
        const uint64 BlobSize = Reader.ReadUInt64();
        const uint8* Blob     = Reader.ReadView(BlobSize);
        if (!Blob)
        {
            return Fail(FString(TEXT("a spline is cut short")));
        }

        OutValue = MakeSpline(FString(TEXT("double")));
        if (BlobSize > 0)
        {
            FBinaryReader SplineReader(Blob, BlobSize);
            const uint8 Header  = SplineReader.ReadUInt8();
            const uint8 Version = Header & 0x0F;
            if (Version < 1 || Version > 3)
            {
                return Fail(FString::Printf(TEXT("a spline has data version %u, which this reader doesn't know"), Version));
            }

            static const CHAR_T* const ValueTypes[] = { TEXT("double"), TEXT("double"), TEXT("float"), TEXT("half"), TEXT("timecode") };
            const uint8 TypeDescriptor = Version > 2 ? (Header & 0x70) >> 4 : (Header & 0x30) >> 4;
            if (TypeDescriptor > 4)
            {
                return Fail(FString(TEXT("a spline's value type is unknown")));
            }

            const FString ValueType((Version <= 2 && (Header & 0x40) != 0) ? TEXT("timecode") : ValueTypes[TypeDescriptor]);
            const bool    bHermite = (Header & 0x80) != 0;
            OutValue.Strings[static_cast<int32>(EUSDSplineText::ValueType)] = ValueType;
            OutValue.Strings[static_cast<int32>(EUSDSplineText::CurveType)] = FString(bHermite ? TEXT("hermite") : TEXT("bezier"));

            const uint8 Extrapolations = SplineReader.ReadUInt8();
            const uint8 PreMode  = Extrapolations & 0x07;
            const uint8 PostMode = (Extrapolations & 0x38) >> 3;
            if (!GetExtrapolationName(PreMode) || !GetExtrapolationName(PostMode))
            {
                return Fail(FString(TEXT("a spline's extrapolation is unknown")));
            }

            OutValue.Strings[static_cast<int32>(EUSDSplineText::PreExtrapolation)]  = FString(GetExtrapolationName(PreMode));
            OutValue.Strings[static_cast<int32>(EUSDSplineText::PostExtrapolation)] = FString(GetExtrapolationName(PostMode));
            if (Version > 2)
            {
                const uint8 Boundaries = SplineReader.ReadUInt8();
                if (Boundaries & 0x1)
                {
                    SetSplineNumber(OutValue, static_cast<int32>(EUSDSplineNumber::PreLoopBoundary), SplineReader.ReadDouble());
                }

                if (Boundaries & 0x2)
                {
                    SetSplineNumber(OutValue, static_cast<int32>(EUSDSplineNumber::PostLoopBoundary), SplineReader.ReadDouble());
                }
            }

            if (PreMode == 3)
            {
                SetSplineNumber(OutValue, static_cast<int32>(EUSDSplineNumber::PreSlope), SplineReader.ReadDouble());
            }

            if (PostMode == 3)
            {
                SetSplineNumber(OutValue, static_cast<int32>(EUSDSplineNumber::PostSlope), SplineReader.ReadDouble());
            }

            if (Extrapolations & 0x40)
            {
                SetSplineNumber(OutValue, static_cast<int32>(EUSDSplineNumber::HasInnerLoops), 1.0);
                SetSplineNumber(OutValue, static_cast<int32>(EUSDSplineNumber::ProtoStart), SplineReader.ReadDouble());
                SetSplineNumber(OutValue, static_cast<int32>(EUSDSplineNumber::ProtoEnd), SplineReader.ReadDouble());
                SetSplineNumber(OutValue, static_cast<int32>(EUSDSplineNumber::NumPreLoops), static_cast<double>(SplineReader.ReadInt32()));
                SetSplineNumber(OutValue, static_cast<int32>(EUSDSplineNumber::NumPostLoops), static_cast<double>(SplineReader.ReadInt32()));
                SetSplineNumber(OutValue, static_cast<int32>(EUSDSplineNumber::ValueOffset), SplineReader.ReadDouble());
            }

            const uint32 NumKnots = SplineReader.ReadUInt32();
            for (uint32 Index = 0; Index < NumKnots && !SplineReader.HasError(); ++Index)
            {
                const uint8 Flags = SplineReader.ReadUInt8();
                FUSDValue   Knot  = MakeKnot(SplineReader.ReadDouble());
                if (!GetInterpolationName((Flags & 0x06) >> 1))
                {
                    return Fail(FString(TEXT("a spline knot's interpolation is unknown")));
                }

                Knot.Strings[static_cast<int32>(EUSDKnotText::NextInterpolation)] = FString(GetInterpolationName((Flags & 0x06) >> 1));
                SetSplineNumber(Knot, static_cast<int32>(EUSDKnotNumber::Value), ReadSplineValue(SplineReader, ValueType));
                if (Flags & 0x01)
                {
                    SetSplineNumber(Knot, static_cast<int32>(EUSDKnotNumber::DualValued), 1.0);
                    SetSplineNumber(Knot, static_cast<int32>(EUSDKnotNumber::PreValue), ReadSplineValue(SplineReader, ValueType));
                }

                if (!bHermite)
                {
                    SetSplineNumber(Knot, static_cast<int32>(EUSDKnotNumber::PreTanWidth), SplineReader.ReadDouble());
                    SetSplineNumber(Knot, static_cast<int32>(EUSDKnotNumber::PostTanWidth), SplineReader.ReadDouble());
                }

                SetSplineNumber(Knot, static_cast<int32>(EUSDKnotNumber::PreTanSlope), ReadSplineValue(SplineReader, ValueType));
                SetSplineNumber(Knot, static_cast<int32>(EUSDKnotNumber::PostTanSlope), ReadSplineValue(SplineReader, ValueType));
                if (Version > 1)
                {
                    const uint8 Algorithms = SplineReader.ReadUInt8();
                    if (!GetTangentAlgorithmName(Algorithms & 0x0F) || !GetTangentAlgorithmName(Algorithms >> 4))
                    {
                        return Fail(FString(TEXT("a spline knot's tangent algorithm is unknown")));
                    }

                    Knot.Strings[static_cast<int32>(EUSDKnotText::PreTanAlgorithm)]  = FString(GetTangentAlgorithmName(Algorithms & 0x0F));
                    Knot.Strings[static_cast<int32>(EUSDKnotText::PostTanAlgorithm)] = FString(GetTangentAlgorithmName(Algorithms >> 4));
                }

                GetChildren(OutValue).Add(::Move(Knot));
            }

            if (SplineReader.HasError())
            {
                return Fail(FString(TEXT("a spline's data is cut short")));
            }

            SortKnots(OutValue);
        }

        const uint64 NumCustomData = Reader.ReadUInt64();
        if (!CheckCount(Reader, NumCustomData, 16))
        {
            return false;
        }

        TArray<FUSDValue>&   Knots     = GetChildren(OutValue);
        const TArray<double> KnotTimes = GetKnotTimes(Knots);
        for (uint64 Index = 0; Index < NumCustomData; ++Index)
        {
            const double Time = Reader.ReadDouble();
            FUSDValue    CustomData;
            if (!ReadDictionary(Reader, CustomData, Depth))
            {
                return false;
            }

            const int32 At = CountTimesBefore(KnotTimes.Size(), Time, [&KnotTimes](int32 Knot) { return KnotTimes[Knot]; });
            if (At < KnotTimes.Size() && KnotTimes[At] == Time)
            {
                GetChildren(Knots[At]).Add(::Move(CustomData));
            }
        }

        return true;
    }

    // An array edit, its literals and its instructions as VtArrayEditOps packs them: each an operation and a count of 56 bits, then the
    // count's arguments
    bool ReadArrayEdit(uint64 Rep, EUSDValueType Type, FUSDValue& OutValue, int32 Depth)
    {
        OutValue = MakeValue(EUSDValueType::ArrayEdit);
        TArray<FUSDValue>& Instructions = GetChildren(OutValue);
        const uint64 Payload = Rep & PAYLOAD_MASK;
        if (Payload == 0)
        {
            return true;
        }

        FBinaryReader Reader = ReaderAt(Payload);
        FUSDValue Literals;
        FUSDValue Indexes;
        if (!UnpackValue(Reader.ReadUInt64(), Literals, Depth + 1) || !UnpackValue(Reader.ReadUInt64(), Indexes, Depth + 1))
        {
            return false;
        }

        if (Literals.Type != Type || !Literals.bArray || Indexes.Type != EUSDValueType::Int64 || !Indexes.bArray)
        {
            return Fail(FString(TEXT("an array edit's literals or instructions have the wrong type")));
        }

        const int64 NumLiterals = GetArrayLength(Literals);
        const int64 NumIndexes  = USD::GetNumElements(Indexes);
        TArray<int64> Words;
        Words.Resize(static_cast<int32>(NumIndexes));
        Memory::Memcpy(Words.Data(), Indexes.Data.Data(), NumIndexes * sizeof(int64));

        int64 At = 0;
        while (At < NumIndexes)
        {
            const uint64 Word  = static_cast<uint64>(Words[static_cast<int32>(At++)]);
            const uint8  Op    = static_cast<uint8>(Word >> 56);
            const int64  Count = static_cast<int64>(Word << 8) >> 8;
            if (Op > static_cast<uint8>(ECrateArrayEditOp::MaxSize) || Count < 0)
            {
                return Fail(FString::Printf(TEXT("an array edit has the unknown operation %u"), Op));
            }

            const ECrateArrayEditOp Operation = static_cast<ECrateArrayEditOp>(Op);
            const bool  bTwoArguments = Operation == ECrateArrayEditOp::WriteLiteral || Operation == ECrateArrayEditOp::WriteRef || Operation == ECrateArrayEditOp::InsertLiteral ||
                                        Operation == ECrateArrayEditOp::InsertRef || Operation == ECrateArrayEditOp::MinSizeFill || Operation == ECrateArrayEditOp::SetSizeFill;
            const int64 Arity = bTwoArguments ? 2 : 1;
            if (Count > (NumIndexes - At) / Arity)
            {
                return Fail(FString(TEXT("an array edit's instructions are cut short")));
            }

            for (int64 Repeat = 0; Repeat < Count; ++Repeat, At += Arity)
            {
                const int64 First  = Words[static_cast<int32>(At)];
                const int64 Second = bTwoArguments ? Words[static_cast<int32>(At + 1)] : -1;
                const bool  bLiteralFirst  = Operation == ECrateArrayEditOp::WriteLiteral || Operation == ECrateArrayEditOp::InsertLiteral;
                const bool  bLiteralSecond = Operation == ECrateArrayEditOp::MinSizeFill || Operation == ECrateArrayEditOp::SetSizeFill;
                if ((bLiteralFirst && (First < 0 || First >= NumLiterals)) || (bLiteralSecond && (Second < 0 || Second >= NumLiterals)))
                {
                    return Fail(FString(TEXT("an array edit names a literal it doesn't have")));
                }

                FUSDValue Instruction = MakeValue(EUSDValueType::Token);
                TArray<FUSDValue>& Operands = GetChildren(Instruction);
                switch (Operation)
                {
                    case ECrateArrayEditOp::WriteLiteral:
                    case ECrateArrayEditOp::InsertLiteral:
                        Instruction.Strings.Add(FString(Operation == ECrateArrayEditOp::WriteLiteral ? TEXT("write") : TEXT("insert")));
                        Operands.Add(GetElement(Literals, First));
                        Operands.Add(MakeIndex(Second));
                        break;

                    case ECrateArrayEditOp::WriteRef:
                    case ECrateArrayEditOp::InsertRef:
                        Instruction.Strings.Add(FString(Operation == ECrateArrayEditOp::WriteRef ? TEXT("write") : TEXT("insert")));
                        Operands.Add(MakeIndex(First));
                        Operands.Add(MakeIndex(Second));
                        break;

                    case ECrateArrayEditOp::EraseRef:
                        Instruction.Strings.Add(FString(TEXT("erase")));
                        Operands.Add(MakeIndex(First));
                        break;

                    default:
                    {
                        const bool bMin = Operation == ECrateArrayEditOp::MinSize || Operation == ECrateArrayEditOp::MinSizeFill;
                        const bool bSet = Operation == ECrateArrayEditOp::SetSize || Operation == ECrateArrayEditOp::SetSizeFill;
                        Instruction.Strings.Add(FString(bMin ? TEXT("minsize") : (bSet ? TEXT("resize") : TEXT("maxsize"))));
                        Operands.Add(MakeSize(First));
                        if (bLiteralSecond)
                        {
                            Operands.Add(GetElement(Literals, Second));
                        }

                        break;
                    }
                }

                Instructions.Add(::Move(Instruction));
            }
        }

        return true;
    }

    // A value from its rep: inlined, an array or array edit, or written at the offset its payload holds
    bool UnpackValue(uint64 Rep, FUSDValue& OutValue, int32 Depth)
    {
        if (Depth > MAX_VALUE_DEPTH)
        {
            return Fail(FString(TEXT("values nest too deeply, or one contains itself")));
        }

        if (Depth > 0 && (++NumFieldValues > MAX_SHARED_FIELD_VALUES + Size || ++NumValues > MAX_SHARED_VALUES + Size))
        {
            return Fail(FString(TEXT("it holds more values than its bytes could, one shared by many")));
        }

        const uint8 TypeNumber = static_cast<uint8>((Rep >> 48) & 0xFF);
        if (TypeNumber == 0 || TypeNumber > static_cast<uint8>(EUSDValueType::AnimationBlock))
        {
            return Fail(FString::Printf(TEXT("it holds a value of crate type %u, which this reader doesn't know"), TypeNumber));
        }

        const EUSDValueType Type = static_cast<EUSDValueType>(TypeNumber);
        if ((Rep & IS_ARRAY_BIT) != 0 || (Rep & IS_ARRAY_EDIT_BIT) != 0)
        {
            if (!IsTypeWithArrays(Type))
            {
                return Fail(FString::Printf(TEXT("it holds an array of crate type %u, which has none"), TypeNumber));
            }

            return (Rep & IS_ARRAY_EDIT_BIT) != 0 ? ReadArrayEdit(Rep, Type, OutValue, Depth) : ReadArray(Rep, Type, OutValue);
        }

        if (IsAlwaysInlined(Type) || (Rep & IS_INLINED_BIT) != 0)
        {
            return ReadInlined(Rep, Type, OutValue);
        }

        FBinaryReader Reader = ReaderAt(Rep & PAYLOAD_MASK);
        OutValue = MakeValue(Type);
        bool bRead = true;
        switch (Type)
        {
            case EUSDValueType::Dictionary:
                bRead = ReadDictionary(Reader, OutValue, Depth);
                break;

            case EUSDValueType::TokenListOp:
            case EUSDValueType::StringListOp:
            case EUSDValueType::PathListOp:
            case EUSDValueType::ReferenceListOp:
            case EUSDValueType::IntListOp:
            case EUSDValueType::Int64ListOp:
            case EUSDValueType::UIntListOp:
            case EUSDValueType::UInt64ListOp:
            case EUSDValueType::PayloadListOp:
            case EUSDValueType::UnregisteredListOp:
                bRead = ReadListOp(Reader, Type, OutValue, Depth);
                break;

            case EUSDValueType::PathVector:
            case EUSDValueType::TokenVector:
            case EUSDValueType::StringVector:
            {
                const uint64 Count = Reader.ReadUInt64();
                bRead = CheckCount(Reader, Count, sizeof(uint32));
                const EUSDValueType ItemType = Type == EUSDValueType::PathVector ? EUSDValueType::Path : (Type == EUSDValueType::TokenVector ? EUSDValueType::Token : EUSDValueType::String);
                for (uint64 Index = 0; bRead && Index < Count; ++Index)
                {
                    FString Text;
                    bRead = ReadTextElement(Reader, ItemType, false, Text);
                    OutValue.Strings.Add(::Move(Text));
                }

                break;
            }

            case EUSDValueType::DoubleVector:
            case EUSDValueType::LayerOffsetVector:
            {
                const uint64 Count = Reader.ReadUInt64();
                const uint64 ElementBytes = Type == EUSDValueType::DoubleVector ? sizeof(double) : sizeof(double) * 2;
                bRead = CheckCount(Reader, Count, ElementBytes);
                if (bRead)
                {
                    OutValue.Data.Resize(static_cast<int32>(Count * ElementBytes));
                    Reader.ReadBytes(OutValue.Data.Data(), Count * ElementBytes);
                }

                break;
            }

            case EUSDValueType::VariantSelectionMap:
            {
                const uint64 Count = Reader.ReadUInt64();
                bRead = CheckCount(Reader, Count, 8);
                for (uint64 Index = 0; bRead && Index < Count; ++Index)
                {
                    FString Set;
                    FString Variant;
                    bRead = ReadTextElement(Reader, EUSDValueType::String, false, Set) && ReadTextElement(Reader, EUSDValueType::String, false, Variant);
                    OutValue.Strings.Add(::Move(Set));
                    OutValue.Strings.Add(::Move(Variant));
                }

                break;
            }

            case EUSDValueType::Relocates:
            {
                const uint64 Count = Reader.ReadUInt64();
                bRead = CheckCount(Reader, Count, 8);
                for (uint64 Index = 0; bRead && Index < Count; ++Index)
                {
                    FString Source;
                    FString Target;
                    bRead = ReadTextElement(Reader, EUSDValueType::Path, false, Source) && ReadTextElement(Reader, EUSDValueType::Path, false, Target);
                    OutValue.Strings.Add(::Move(Source));
                    OutValue.Strings.Add(::Move(Target));
                }

                break;
            }

            case EUSDValueType::TimeSamples:
                bRead = ReadTimeSamples(Reader, OutValue, Depth);
                break;

            case EUSDValueType::Payload:
                bRead = ReadReference(Reader, EUSDValueType::Payload, OutValue, Depth);
                break;

            case EUSDValueType::PathExpression:
            {
                FString Text;
                bRead = ReadTextElement(Reader, EUSDValueType::String, false, Text);
                OutValue.Strings.Add(::Move(Text));
                break;
            }

            case EUSDValueType::Value:
            case EUSDValueType::UnregisteredValue:
            {
                FUSDValue Nested;
                bRead = ReadNestedValue(Reader, Nested, Depth);
                if (Type == EUSDValueType::Value)
                {
                    OutValue = ::Move(Nested);
                }
                else
                {
                    GetChildren(OutValue).Add(::Move(Nested));
                }

                break;
            }

            case EUSDValueType::Spline:
                bRead = ReadSpline(Reader, OutValue, Depth);
                break;

            default:
            {
                // Numbers too large to inline: doubles, 64-bit integers, time codes, vectors, quaternions and matrices
                const int32 ElementSize = USD::GetComponentSize(Type) * USD::GetNumComponents(Type);
                if (ElementSize == 0)
                {
                    return Fail(FString::Printf(TEXT("it holds a value of crate type %u where only an inlined one can be"), TypeNumber));
                }

                OutValue.Data.Resize(ElementSize);
                Reader.ReadBytes(OutValue.Data.Data(), static_cast<uint64>(ElementSize));
                break;
            }
        }

        return bRead && (!Reader.HasError() || Fail(FString::Printf(TEXT("a value of crate type %u is cut short"), TypeNumber)));
    }

    const uint8* Data;
    uint64       Size;
    uint8        MinorVersion = 0;
    uint8        PatchVersion = 0;

    TArray<FCrateSection> Sections;
    TArray<FString>       Tokens;
    TArray<uint32>        Strings;
    TArray<FCrateField>   Fields;
    TArray<uint32>        FieldSets;
    TArray<FString>       Paths;
    TArray<FCrateSpec>    Specs;
    FString               Error;

    uint64 NumPathCharacters = 0;
    uint64 NumFieldValues    = 0;
    uint64 NumValues         = 0;
};

// The payload field as crates before 0.8.0 hold it, one payload, made the list op it has been since. One without an asset said there's no
// payload then, as payloads inside the same layer came with the list op
static void ConvertPayload(FUSDValue& InOutValue)
{
    FUSDValue ListOp = MakeListOp(EUSDValueType::PayloadListOp);
    ListOp.Data[0] = 1;
    if (!InOutValue.Strings.IsEmpty() && !InOutValue.Strings[0].IsEmpty())
    {
        GetChildren((*ListOp.Children)[static_cast<int32>(EUSDListOpPart::Explicit)]).Add(::Move(InOutValue));
    }

    InOutValue = ::Move(ListOp);
}

// Crate files don't store target and connection specs, which have no fields: as OpenUSD does, there's one for each path a property's explicit
// targets or connections name, or else its added, prepended and appended ones
static void AddTargetSpecs(FUSDLayer& Layer)
{
    const int32 NumSpecs = Layer.Specs.Size();
    for (int32 Index = 0; Index < NumSpecs; ++Index)
    {
        const EUSDSpecType Type = Layer.Specs[Index].Type;
        const FUSDValue*   ListOp = USD::FindField(Layer.Specs[Index], Type == EUSDSpecType::Relationship ? TEXT("targetPaths") : TEXT("connectionPaths"));
        if ((Type != EUSDSpecType::Attribute && Type != EUSDSpecType::Relationship) || !ListOp || ListOp->Type != EUSDValueType::PathListOp)
        {
            continue;
        }

        TArray<FString> Targets;
        if (ListOp->Data[0] != 0)
        {
            Targets = (*ListOp->Children)[static_cast<int32>(EUSDListOpPart::Explicit)].Strings;
        }
        else
        {
            for (EUSDListOpPart Part : { EUSDListOpPart::Added, EUSDListOpPart::Prepended, EUSDListOpPart::Appended })
            {
                for (const FString& Target : (*ListOp->Children)[static_cast<int32>(Part)].Strings)
                {
                    if (!Targets.Contains(Target))
                    {
                        Targets.Add(Target);
                    }
                }
            }
        }

        const FString PropertyPath = Layer.Specs[Index].Path;
        for (const FString& Target : Targets)
        {
            const FString TargetPath = PropertyPath + TEXT("[") + Target + TEXT("]");
            if (!Layer.SpecIndices.Find(TargetPath))
            {
                Layer.SpecIndices.Add(TargetPath, Layer.Specs.Size());
                FUSDSpec& Spec = Layer.Specs.Emplace();
                Spec.Path = TargetPath;
                Spec.Type = Type == EUSDSpecType::Relationship ? EUSDSpecType::RelationshipTarget : EUSDSpecType::Connection;
            }
        }
    }
}

bool FCrateReader::Read(FUSDLayer& OutLayer, FString& OutError)
{
    OutLayer = FUSDLayer();
    const bool bStructure = ReadBootStrap() && ReadTokens() && ReadIndexes("STRINGS", Strings, false) && ReadFields() && ReadIndexes("FIELDSETS", FieldSets, true) &&
                            ReadPaths() && ReadSpecs();
    if (!bStructure)
    {
        OutError = Error;
        return false;
    }

    if (!FieldSets.IsEmpty())
    {
        FieldSets.Last() = FIELD_SET_TERMINATOR;
    }

    // Each field name's type of value, looked up once
    TMap<uint32, EUSDValueType> TokenTypes;
    FString                     Mistyped;
    int32                       NumMistyped = 0;
    for (const FCrateSpec& CrateSpec : Specs)
    {
        if (CrateSpec.Path >= static_cast<uint32>(Paths.Size()) || Paths[CrateSpec.Path].IsEmpty() || CrateSpec.Type == 0 || CrateSpec.Type > static_cast<uint32>(EUSDSpecType::VariantSet))
        {
            OutError = FString(TEXT("a spec has no path or an unknown spec type"));
            return false;
        }

        if (OutLayer.SpecIndices.Find(Paths[CrateSpec.Path]))
        {
            OutError = FString::Printf(TEXT("the spec at %s is repeated"), *Paths[CrateSpec.Path]);
            return false;
        }

        OutLayer.SpecIndices.Add(Paths[CrateSpec.Path], OutLayer.Specs.Size());
        FUSDSpec& Spec = OutLayer.Specs.Emplace();
        Spec.Path = Paths[CrateSpec.Path];
        Spec.Type = static_cast<EUSDSpecType>(CrateSpec.Type);
        for (uint32 Index = CrateSpec.FieldSet; Index < static_cast<uint32>(FieldSets.Size()) && FieldSets[Index] != FIELD_SET_TERMINATOR; ++Index)
        {
            const uint32 FieldIndex = FieldSets[Index];
            if (FieldIndex >= static_cast<uint32>(Fields.Size()) || Fields[FieldIndex].Token >= static_cast<uint32>(Tokens.Size()))
            {
                OutError = FString::Printf(TEXT("the spec at %s names a field that isn't there"), *Spec.Path);
                return false;
            }

            FUSDField& Field = Spec.Fields.Emplace();
            Field.Name = Tokens[Fields[FieldIndex].Token];
            NumFieldValues = 0;
            if (!UnpackValue(Fields[FieldIndex].Rep, Field.Value, 0))
            {
                OutError = FString::Printf(TEXT("%s's %s: %s"), *Spec.Path, *Field.Name, *Error);
                return false;
            }

            if (Field.Value.Type == EUSDValueType::Payload && Field.Name == TEXT("payload"))
            {
                ConvertPayload(Field.Value);
            }

            const uint32         Token = Fields[FieldIndex].Token;
            const EUSDValueType* Known = TokenTypes.Find(Token);
            const EUSDValueType  Type  = Known ? *Known : GetFieldType(Field.Name);
            if (!Known)
            {
                TokenTypes.Add(Token, Type);
            }

            if (Type != EUSDValueType::Invalid && (Field.Value.Type != Type || Field.Value.bArray))
            {
                Mistyped = NumMistyped++ == 0 ? Spec.Path + TEXT("'s ") + Field.Name : Mistyped;
                Spec.Fields.Pop();
                continue;
            }

            if (Type == EUSDValueType::TokenVector && !HasValidNames(Field.Name, Field.Value.Strings))
            {
                OutError = FString::Printf(TEXT("%s's %s has a name that can't be in a path"), *Spec.Path, *Field.Name);
                return false;
            }
        }
    }

    if (NumMistyped > 0)
    {
        OutLayer.Warnings.Add(NumMistyped == 1 ? FString::Printf(TEXT("%s holds a value of another type than the field has, so it's left out"), *Mistyped)
                                               : FString::Printf(TEXT("%d fields hold values of another type than they have, so they're left out, the first of them %s"), NumMistyped, *Mistyped));
    }

    AddTargetSpecs(OutLayer);
    AddRequiredFields(OutLayer);
    return true;
}

bool USD::ReadUSDC(const uint8* Data, uint64 Size, FUSDLayer& OutLayer, FString& OutError)
{
    TRACE_SCOPE(TEXT("USD: read crate"));
    FCrateReader Reader(Data, Size);
    return Reader.Read(OutLayer, OutError);
}
