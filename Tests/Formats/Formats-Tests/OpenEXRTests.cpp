#include "FormatsTests.h"

#include <Core/Containers/StringConversion.h>
#include <Core/Filesystem/File.h>
#include <Core/Math/Float.h>
#include <Core/Math/Math.h>
#include <Core/Misc/Paths.h>
#include <Core/Platform/PlatformFile.h>
#include <Core/Templates/NumericLimits.h>
#include <FormatOpenEXR/HTJ2K.h>
#include <FormatOpenEXR/OpenEXR.h>

#include "TestCommon/TestMacros.h"
#include "TestCommon/TestMath.h"

// The fixtures' image, written by Fixtures/EXR/write_exr_fixtures.py with Blender 5.2: 37 x 21 pixels, its rows bottom-up in Blender and so
// flipped in the file
static constexpr int32 FIXTURE_WIDTH  = 37;
static constexpr int32 FIXTURE_HEIGHT = 21;

static float GetFixtureValue(int32 X, int32 Row, int32 Channel)
{
    const int32 Y = FIXTURE_HEIGHT - 1 - Row;
    switch (Channel)
    {
        case 0:  return float(X) / float(FIXTURE_WIDTH - 1);
        case 1:  return float(Y) / float(FIXTURE_HEIGHT - 1);
        case 2:  return float((X * 7 + Y * 13) % 17) / 16.0f * 4.0f - 1.0f;
        default: return 0.25f + 0.5f * float((X + Y) % 2);
    }
}

// The tiled fixtures' value at a level's pixel, written by Fixtures/EXR/write_exr_tiled_fixtures.py, for channel R, G, B or Z, 0 to 3; the
// tests' own ripmaps use it too
static float GetTiledValue(int32 X, int32 Y, int32 Channel, int32 Level)
{
    return float((X + Y * 2 + Channel * 5 + Level * 9) % 64) / 64.0f;
}

// The structure fixtures' value for colour channel R, G, B or A, 0 to 3, of picture K, written by Fixtures/EXR/write_exr_structure_fixtures.py
static float GetStructureValue(int32 X, int32 Y, int32 Channel, int32 K)
{
    return float((X * 3 + Y * 5 + Channel * 7 + K * 11) % 16) / 16.0f;
}

// Whether RGBA colours over Width x Height hold picture K, with an alpha of 1
static bool MatchesStructurePicture(const TArray64<float>& Colors, int32 Width, int32 Height, int32 K)
{
    if (Colors.Size() != Width * Height * 4)
    {
        return false;
    }

    for (int32 Pixel = 0; Pixel < Width * Height; ++Pixel)
    {
        for (int32 Channel = 0; Channel < 4; ++Channel)
        {
            const float Expected = Channel == 3 ? 1.0f : GetStructureValue(Pixel % Width, Pixel / Width, Channel, K);
            if (Colors[Pixel * 4 + Channel] != Expected)
            {
                return false;
            }
        }
    }

    return true;
}

static FString GetFixturePath(const CHAR_T* Name)
{
    return Paths::GetEngineDir() + TEXT("/Tests/Formats/Formats-Tests/Fixtures/EXR/") + Name;
}

static bool ReadFixtureFile(const CHAR_T* Name, FEXRFile& OutFile, FString& OutError)
{
    TArray<uint8>           Bytes;
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(GetFixturePath(Name));
    if (!FileHandle || !File::ReadFile(FileHandle.Get(), Bytes))
    {
        OutError = FString(TEXT("the fixture can't be read"));
        return false;
    }

    return OpenEXR::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), OutFile, OutError);
}

// A single-part fixture's one part
static bool ReadFixture(const CHAR_T* Name, FEXRImage& OutImage, FString& OutError)
{
    FEXRFile File;
    if (!ReadFixtureFile(Name, File, OutError) || File.Parts.Size() != 1)
    {
        return false;
    }

    OutImage = ::Move(File.Parts[0]);
    return true;
}

// The fixture's R, G, B and A, which the file stores as A, B, G, R
static bool MatchesFixture(const FEXRImage& Image, float Tolerance)
{
    const CHAR_T* Names[4] = { TEXT("R"), TEXT("G"), TEXT("B"), TEXT("A") };
    for (int32 Channel = 0; Channel < 4; ++Channel)
    {
        const int32 Index = OpenEXR::FindChannel(Image, Names[Channel]);
        if (Index < 0)
        {
            return false;
        }

        TArray64<float> Values;
        OpenEXR::GetChannelFloats(Image, Index, Values);
        if (Values.Size() != FIXTURE_WIDTH * FIXTURE_HEIGHT)
        {
            return false;
        }

        for (int32 Row = 0; Row < FIXTURE_HEIGHT; ++Row)
        {
            for (int32 X = 0; X < FIXTURE_WIDTH; ++X)
            {
                if (!TestMath::IsNearRelative(Values[Row * FIXTURE_WIDTH + X], GetFixtureValue(X, Row, Channel), Tolerance))
                {
                    return false;
                }
            }
        }
    }

    return true;
}

// The largest difference between the named channel of two images, relative for values above 1
static double GetLargestDifference(const FEXRImage& First, const FEXRImage& Second, const CHAR_T* Name)
{
    const int32 FirstIndex  = OpenEXR::FindChannel(First, FString(Name));
    const int32 SecondIndex = OpenEXR::FindChannel(Second, FString(Name));
    if (FirstIndex < 0 || SecondIndex < 0)
    {
        return TNumericLimits<double>::Max();
    }

    TArray64<float> FirstValues;
    TArray64<float> SecondValues;
    OpenEXR::GetChannelFloats(First, FirstIndex, FirstValues);
    OpenEXR::GetChannelFloats(Second, SecondIndex, SecondValues);
    if (FirstValues.Size() != SecondValues.Size())
    {
        return TNumericLimits<double>::Max();
    }

    double Largest = 0.0;
    for (int32 Index = 0; Index < FirstValues.Size(); ++Index)
    {
        Largest = Math::Max(Largest, TestMath::GetDifference(FirstValues[Index], SecondValues[Index]) / Math::Max(1.0f, Math::Abs(SecondValues[Index])));
    }

    return Largest;
}

// Whether every channel of the first image holds exactly the values of the channel of that name in the second
static bool HasSameValues(const FEXRImage& First, const FEXRImage& Second)
{
    for (const FEXRChannel& Channel : First.Header.Channels)
    {
        if (GetLargestDifference(First, Second, *Channel.Name) != 0.0f)
        {
            return false;
        }
    }

    return !First.Header.Channels.IsEmpty();
}

static bool HasSameSamples(const FEXRImage& First, const FEXRImage& Second)
{
    if (First.Levels.Size() != Second.Levels.Size())
    {
        return false;
    }

    for (int32 LevelIndex = 0; LevelIndex < First.Levels.Size(); ++LevelIndex)
    {
        const TArray<TArray64<uint8>>& FirstData  = First.Levels[LevelIndex].ChannelData;
        const TArray<TArray64<uint8>>& SecondData = Second.Levels[LevelIndex].ChannelData;
        if (FirstData.Size() != SecondData.Size())
        {
            return false;
        }

        for (int32 Index = 0; Index < FirstData.Size(); ++Index)
        {
            if (FirstData[Index].Size() != SecondData[Index].Size() || Memory::Memcmp(FirstData[Index].Data(), SecondData[Index].Data(), FirstData[Index].Size()) != 0)
            {
                return false;
            }
        }
    }

    return true;
}

// Whether a DWA decode matches OpenEXR's own in R, G and B over every level, to the rounding of its inverse DCT: OpenEXR's SIMD inverse DCT
// orders its float operations differently from the scalar one this reader follows, so a few samples round to a neighbouring half
static bool MatchesOpenEXRDecode(const FEXRImage& Ours, const FEXRImage& Theirs)
{
    if (Ours.Levels.Size() != Theirs.Levels.Size())
    {
        return false;
    }

    for (const CHAR_T* Name : { TEXT("R"), TEXT("G"), TEXT("B") })
    {
        const int32 OurIndex   = OpenEXR::FindChannel(Ours, FString(Name));
        const int32 TheirIndex = OpenEXR::FindChannel(Theirs, FString(Name));
        if (OurIndex < 0 || TheirIndex < 0)
        {
            return false;
        }

        int64 NumDifferent = 0;
        int64 NumSamples   = 0;
        for (int32 LevelIndex = 0; LevelIndex < Ours.Levels.Size(); ++LevelIndex)
        {
            TArray64<float> OurValues;
            TArray64<float> TheirValues;
            OpenEXR::GetChannelFloats(Ours, OurIndex, OurValues, LevelIndex);
            OpenEXR::GetChannelFloats(Theirs, TheirIndex, TheirValues, LevelIndex);
            if (OurValues.Size() != TheirValues.Size() || OurValues.IsEmpty())
            {
                return false;
            }

            for (int32 Index = 0; Index < OurValues.Size(); ++Index)
            {
                if (!TestMath::IsNearRelative(OurValues[Index], TheirValues[Index], 0.004))
                {
                    return false;
                }

                NumDifferent += OurValues[Index] != TheirValues[Index] ? 1 : 0;
            }

            NumSamples += OurValues.Size();
        }

        if (NumDifferent * 100 > NumSamples)
        {
            return false;
        }
    }

    return true;
}

// Whether every level holds the tiled fixtures' value in one channel, 0 to 3 for R, G, B and Z, LevelBase giving each level's number in it
static bool MatchesTiledChannel(const FEXRImage& Image, int32 Channel, int32 (*LevelBase)(const FEXRLevel&))
{
    const CHAR_T* Names[4] = { TEXT("R"), TEXT("G"), TEXT("B"), TEXT("Z") };
    const int32   Index    = OpenEXR::FindChannel(Image, FString(Names[Channel]));
    if (Index < 0)
    {
        return false;
    }

    for (int32 LevelIndex = 0; LevelIndex < Image.Levels.Size(); ++LevelIndex)
    {
        const FEXRLevel& Level = Image.Levels[LevelIndex];

        TArray64<float> Values;
        OpenEXR::GetChannelFloats(Image, Index, Values, LevelIndex);
        if (Values.Size() != Level.Width * Level.Height)
        {
            return false;
        }

        for (int32 Y = 0; Y < Level.Height; ++Y)
        {
            for (int32 X = 0; X < Level.Width; ++X)
            {
                if (Values[Y * Level.Width + X] != GetTiledValue(X, Y, Channel, LevelBase(Level)))
                {
                    return false;
                }
            }
        }
    }

    return true;
}

// Whether a tiled fixture's R, G, B and Z hold its value in every level, which the file stores as B, G, R and Z
static bool MatchesTiledFixture(const FEXRImage& Image)
{
    const auto MipLevel = [](const FEXRLevel& Level) { return Level.LevelX; };
    return MatchesTiledChannel(Image, 0, MipLevel) && MatchesTiledChannel(Image, 1, MipLevel) && MatchesTiledChannel(Image, 2, MipLevel) && MatchesTiledChannel(Image, 3, MipLevel);
}

// Whether the image stores exactly these mipmap levels, Sizes holding each one's width and height in turn
static bool HasMipLevels(const FEXRImage& Image, const int32* Sizes, int32 NumLevels)
{
    if (Image.Levels.Size() != NumLevels)
    {
        return false;
    }

    for (int32 Index = 0; Index < NumLevels; ++Index)
    {
        const FEXRLevel& Level = Image.Levels[Index];
        if (Level.LevelX != Index || Level.LevelY != Index || Level.Width != Sizes[Index * 2] || Level.Height != Sizes[Index * 2 + 1])
        {
            return false;
        }
    }

    return true;
}

// Builds a small scanline or tiled EXR with no compression, for what Blender doesn't write
class FEXRWriter
{
public:
    struct FTile
    {
        int32         TileX  = 0;
        int32         TileY  = 0;
        int32         LevelX = 0;
        int32         LevelY = 0;
        TArray<uint8> Data;
    };

    static void AppendInt(TArray<uint8>& Bytes, int32 Value)
    {
        for (int32 Byte = 0; Byte < 4; ++Byte)
        {
            Bytes.Add(static_cast<uint8>(uint32(Value) >> (Byte * 8)));
        }
    }

    static void AppendInt64(TArray<uint8>& Bytes, uint64 Value)
    {
        for (int32 Byte = 0; Byte < 8; ++Byte)
        {
            Bytes.Add(static_cast<uint8>(Value >> (Byte * 8)));
        }
    }

    static void AppendHalf(TArray<uint8>& Bytes, float Value)
    {
        const FFloat16 Half(Value);
        Bytes.Add(static_cast<uint8>(Half.Encoded & 0xFF));
        Bytes.Add(static_cast<uint8>(Half.Encoded >> 8));
    }

    static void AppendFloat(TArray<uint8>& Bytes, float Value)
    {
        uint32 Bits = 0;
        Memory::Memcpy(&Bits, &Value, sizeof(float));
        AppendInt(Bytes, int32(Bits));
    }

    void AddChannel(const ANSICHAR* Name, EEXRPixelType Type, int32 XSampling = 1, int32 YSampling = 1, bool bLinear = false)
    {
        AppendString(ChannelList, Name);
        AppendInt(ChannelList, int32(Type));
        ChannelList.Append({ static_cast<uint8>(bLinear ? 1 : 0), 0, 0, 0 });
        AppendInt(ChannelList, XSampling);
        AppendInt(ChannelList, YSampling);
    }

    /**
     * @brief A deep scanline file of lines grouped LinesPerChunk to a chunk, each chunk given as its packed sample count table and samples, and
     * the samples' unpacked size
     */
    TArray<uint8> WriteDeep(int32 MinX, int32 MinY, int32 MaxX, int32 MaxY, int32 LinesPerChunk, const TArray<TArray<uint8>>& Tables, const TArray<TArray<uint8>>& Samples,
        const TArray<uint64>& UnpackedSizes)
    {
        TArray<uint8> File = WriteHeader(MinX, MinY, MaxX, MaxY, 0x800, {}, true);

        uint64 Offset = uint64(File.Size()) + uint64(Tables.Size()) * 8;
        for (int32 Index = 0; Index < Tables.Size(); ++Index)
        {
            AppendInt64(File, Offset);
            Offset += 4 + 24 + uint64(Tables[Index].Size()) + uint64(Samples[Index].Size());
        }

        for (int32 Index = 0; Index < Tables.Size(); ++Index)
        {
            AppendInt(File, MinY + Index * LinesPerChunk);
            AppendInt64(File, uint64(Tables[Index].Size()));
            AppendInt64(File, uint64(Samples[Index].Size()));
            AppendInt64(File, UnpackedSizes[Index]);
            File.Append(Tables[Index]);
            File.Append(Samples[Index]);
        }

        return File;
    }

    /** @brief A display window other than the data window, as its corners' x and y */
    void SetDisplayWindow(const TArray<int32>& InDisplayWindow)
    {
        DisplayWindow = InDisplayWindow;
    }

    /** @brief An attribute after those every header has */
    void AddAttribute(const ANSICHAR* Name, const ANSICHAR* Type, const TArray<uint8>& Value)
    {
        AppendAttribute(ExtraAttributes, Name, Type, Value);
    }

    /** @brief The compression the header names; the chunks given have to be compressed that way already */
    void SetCompression(EEXRCompression InCompression)
    {
        Compression = InCompression;
    }

    TArray<uint8> Write(int32 MinX, int32 MinY, int32 MaxX, int32 MaxY, uint32 Flags, const TArray<TArray<uint8>>& Lines)
    {
        TArray<uint8> File = WriteHeader(MinX, MinY, MaxX, MaxY, Flags, {}, false);

        uint64 Offset = uint64(File.Size()) + uint64(Lines.Size()) * 8;
        for (const TArray<uint8>& Line : Lines)
        {
            AppendInt64(File, Offset);
            Offset += 8 + uint64(Line.Size());
        }

        for (int32 Index = 0; Index < Lines.Size(); ++Index)
        {
            AppendInt(File, MinY + Index);
            AppendInt(File, Lines[Index].Size());
            File.Append(Lines[Index]);
        }

        return File;
    }

    /** @brief Tiles in the offset table's order, which the file stores last to first; Mode is the level mode plus the rounding times 16 */
    TArray<uint8> WriteTiled(int32 MinX, int32 MinY, int32 MaxX, int32 MaxY, int32 TileWidth, int32 TileHeight, uint8 Mode, const TArray<FTile>& Tiles)
    {
        TArray<uint8> TileDesc;
        AppendInt(TileDesc, TileWidth);
        AppendInt(TileDesc, TileHeight);
        TileDesc.Add(Mode);

        TArray<uint8> File = WriteHeader(MinX, MinY, MaxX, MaxY, 0x200, TileDesc, false);

        TArray<uint64> Offsets;
        Offsets.Resize(Tiles.Size());

        uint64 Offset = uint64(File.Size()) + uint64(Tiles.Size()) * 8;
        for (int32 Index = Tiles.Size() - 1; Index >= 0; --Index)
        {
            Offsets[Index] = Offset;
            Offset        += 20 + uint64(Tiles[Index].Data.Size());
        }

        for (uint64 TileOffset : Offsets)
        {
            AppendInt64(File, TileOffset);
        }

        for (int32 Index = Tiles.Size() - 1; Index >= 0; --Index)
        {
            const FTile& Tile = Tiles[Index];
            for (int32 Value : { Tile.TileX, Tile.TileY, Tile.LevelX, Tile.LevelY, Tile.Data.Size() })
            {
                AppendInt(File, Value);
            }

            File.Append(Tile.Data);
        }

        return File;
    }

private:
    static void AppendString(TArray<uint8>& Bytes, const ANSICHAR* Text)
    {
        while (*Text)
        {
            Bytes.Add(static_cast<uint8>(*Text++));
        }

        Bytes.Add(0);
    }

    static void AppendAttribute(TArray<uint8>& Bytes, const ANSICHAR* Name, const ANSICHAR* Type, const TArray<uint8>& Value)
    {
        AppendString(Bytes, Name);
        AppendString(Bytes, Type);
        AppendInt(Bytes, Value.Size());
        Bytes.Append(Value);
    }

    TArray<uint8> WriteHeader(int32 MinX, int32 MinY, int32 MaxX, int32 MaxY, uint32 Flags, const TArray<uint8>& TileDesc, bool bDeep) const
    {
        TArray<uint8> File;
        AppendInt(File, 20000630);
        AppendInt(File, int32(2 | Flags));

        TArray<uint8> Channels = ChannelList;
        Channels.Add(0);

        TArray<uint8> Box;
        for (int32 Value : { MinX, MinY, MaxX, MaxY })
        {
            AppendInt(Box, Value);
        }

        TArray<uint8> Display;
        for (int32 Value : DisplayWindow)
        {
            AppendInt(Display, Value);
        }

        AppendAttribute(File, "channels", "chlist", Channels);
        AppendAttribute(File, "compression", "compression", { static_cast<uint8>(Compression) });
        AppendAttribute(File, "dataWindow", "box2i", Box);
        AppendAttribute(File, "displayWindow", "box2i", Display.IsEmpty() ? Box : Display);
        AppendAttribute(File, "lineOrder", "lineOrder", { 0 });
        if (!TileDesc.IsEmpty())
        {
            AppendAttribute(File, "tiles", "tiledesc", TileDesc);
        }

        if (bDeep)
        {
            const ANSICHAR* Type = "deepscanline";
            AppendAttribute(File, "type", "string", TArray<uint8>(reinterpret_cast<const uint8*>(Type), 12));
        }

        File.Append(ExtraAttributes);
        File.Add(0);
        return File;
    }

    TArray<uint8>   ChannelList;
    TArray<uint8>   ExtraAttributes;
    TArray<int32>   DisplayWindow;
    EEXRCompression Compression = EEXRCompression::None;
};

static TArray<uint8> MakeTextBytes(const ANSICHAR* Text)
{
    TArray<uint8> Bytes;
    while (*Text)
    {
        Bytes.Add(static_cast<uint8>(*Text++));
    }

    return Bytes;
}

static bool ReadFixtureBytes(const CHAR_T* Name, TArray<uint8>& OutBytes)
{
    TFileRef<IPlatformFile> FileHandle = FPlatformFile::OpenForRead(GetFixturePath(Name));
    return FileHandle && File::ReadFile(FileHandle.Get(), OutBytes);
}

// A single-part file's one part
static bool ReadBytes(const TArray<uint8>& Bytes, FEXRImage& OutImage, FString& OutError)
{
    FEXRFile File;
    if (!OpenEXR::Read(Bytes.Data(), static_cast<uint64>(Bytes.Size()), File, OutError) || File.Parts.Size() != 1)
    {
        return false;
    }

    OutImage = ::Move(File.Parts[0]);
    return true;
}

// A zlib stream (RFC 1950) of one stored block, at most 65535 bytes
static TArray<uint8> MakeStoredZlib(const TArray<uint8>& Content)
{
    const uint32  Size   = static_cast<uint32>(Content.Size());
    TArray<uint8> Stream = { 0x78, 0x01, 0x01, static_cast<uint8>(Size), static_cast<uint8>(Size >> 8), static_cast<uint8>(~Size), static_cast<uint8>(~Size >> 8) };
    Stream.Append(Content);

    uint32 First  = 1;
    uint32 Second = 0;
    for (const uint8 Byte : Content)
    {
        First  = (First + Byte) % 65521;
        Second = (Second + First) % 65521;
    }

    Stream.Append({ static_cast<uint8>(Second >> 8), static_cast<uint8>(Second), static_cast<uint8>(First >> 8), static_cast<uint8>(First) });
    return Stream;
}

// A DWA chunk of one lossy channel: how many AC values it says it holds and their deflated bytes, and its DC values, deflated here. It's of
// version 1, which has its rules built in, or of version 2 with those given
static TArray<uint8> MakeDWAChunk(uint64 NumAcValues, const TArray<uint8>& Ac, const TArray<uint8>& DcValues, const TArray<uint8>& Rules = {})
{
    // Half bytes split apart, then each the difference from the one before plus 128
    TArray<uint8> Predicted;
    for (int32 Part = 0; Part < 2; ++Part)
    {
        for (int32 Index = Part; Index < DcValues.Size(); Index += 2)
        {
            Predicted.Add(DcValues[Index]);
        }
    }

    for (int32 Index = Predicted.Size() - 1; Index > 0; --Index)
    {
        Predicted[Index] = static_cast<uint8>(Predicted[Index] - Predicted[Index - 1] + 128);
    }

    // The version, the unknown, AC, DC and RLE sizes, the AC and DC counts, and DEFLATE for the AC values
    const TArray<uint8> Dc = MakeStoredZlib(Predicted);
    TArray<uint8>       Chunk;
    for (const uint64 Counter : { uint64(Rules.IsEmpty() ? 1 : 2), uint64(0), uint64(0), uint64(Ac.Size()), uint64(Dc.Size()), uint64(0), uint64(0), uint64(0), NumAcValues, uint64(DcValues.Size() / 2), uint64(1) })
    {
        FEXRWriter::AppendInt64(Chunk, Counter);
    }

    if (!Rules.IsEmpty())
    {
        Chunk.Append({ static_cast<uint8>(Rules.Size() + 2), 0 });
        Chunk.Append(Rules);
    }

    Chunk.Append(Ac);
    Chunk.Append(Dc);
    return Chunk;
}

// A Zstandard frame (RFC 8878) holding the bytes in raw blocks of at most 128 KB, with its content size and no checksum
static TArray<uint8> MakeZstdFrame(const TArray<uint8>& Content)
{
    // The magic number, then a descriptor for one segment whose size takes 4 bytes
    TArray<uint8> Frame = { 0x28, 0xB5, 0x2F, 0xFD, 0xA0 };
    FEXRWriter::AppendInt(Frame, Content.Size());

    int32 Offset = 0;
    do
    {
        const int32  Size   = Math::Min(Content.Size() - Offset, 128 * 1024);
        const uint32 Header = (uint32(Size) << 3) | (Offset + Size == Content.Size() ? 1u : 0u);
        Frame.Append({ static_cast<uint8>(Header), static_cast<uint8>(Header >> 8), static_cast<uint8>(Header >> 16) });
        Frame.Append(Content.Data() + Offset, Size);
        Offset += Size;
    }
    while (Offset < Content.Size());

    return Frame;
}

// A ZSTD chunk as OpenEXR 3.5's encoder makes one from each line's row of each channel, empty where the channel isn't sampled: the 2-byte
// channels' rows and then the 4-byte channels', line by line, each row's values as differences from the one before when bDelta, each group
// with its size in front and its bytes shuffled into planes, in a Zstandard frame after OpenEXR's header
static TArray<uint8> MakeZstdChunk(const TArray<TArray<TArray<uint8>>>& Lines, const TArray<int32>& ValueSizes, bool bDelta)
{
    TArray<uint8> Groups[2];
    for (const TArray<TArray<uint8>>& Rows : Lines)
    {
        for (int32 Channel = 0; Channel < Rows.Size(); ++Channel)
        {
            TArray<uint8> Row  = Rows[Channel];
            const int32   Size = ValueSizes[Channel];
            for (int32 Index = Row.Size() / Size - 1; bDelta && Index > 0; --Index)
            {
                uint32 Value    = 0;
                uint32 Previous = 0;
                Memory::Memcpy(&Value, &Row[Index * Size], Size);
                Memory::Memcpy(&Previous, &Row[(Index - 1) * Size], Size);
                Value -= Previous;
                Memory::Memcpy(&Row[Index * Size], &Value, Size);
            }

            Groups[Size == 2 ? 0 : 1].Append(Row);
        }
    }

    TArray<uint8> Inner;
    for (int32 Group = 0; Group < 2; ++Group)
    {
        const int32 Size      = Group == 0 ? 2 : 4;
        const int32 NumValues = Groups[Group].Size() / Size;
        if (NumValues == 0)
        {
            continue;
        }

        FEXRWriter::AppendInt64(Inner, uint64(Groups[Group].Size()));
        for (int32 Byte = 0; Byte < Size; ++Byte)
        {
            for (int32 Value = 0; Value < NumValues; ++Value)
            {
                Inner.Add(Groups[Group][Value * Size + Byte]);
            }
        }
    }

    const TArray<uint8> Frame = MakeZstdFrame(Inner);

    TArray<uint8> Chunk;
    FEXRWriter::AppendInt64(Chunk, 8248453963162350458ull);
    FEXRWriter::AppendInt(Chunk, bDelta ? 2 : 1);
    FEXRWriter::AppendInt(Chunk, bDelta ? 1 : 0);
    FEXRWriter::AppendInt64(Chunk, uint64(Frame.Size()));
    Chunk.Append(Frame);
    return Chunk;
}

// The rows of one line of the ZSTD tests' image, x 0 to 3: A, C (every other pixel and line) and ID, or A and ID only when bTiled, then Z
static TArray<TArray<uint8>> MakeZstdRows(int32 Y, bool bTiled)
{
    TArray<TArray<uint8>> Rows;
    TArray<uint8>&        Alpha = Rows.Emplace();
    for (int32 X = 0; X < 4; ++X)
    {
        FEXRWriter::AppendHalf(Alpha, float(X) * 0.25f + float(Y));
    }

    if (!bTiled)
    {
        TArray<uint8>& Chroma = Rows.Emplace();
        for (int32 X = 0; X < 4 && Y % 2 == 0; X += 2)
        {
            FEXRWriter::AppendHalf(Chroma, -float(X + Y));
        }
    }

    TArray<uint8>& Ids   = Rows.Emplace();
    TArray<uint8>& Depth = Rows.Emplace();
    for (int32 X = 0; X < 4; ++X)
    {
        FEXRWriter::AppendInt(Ids, 70000 * X + Y);
        FEXRWriter::AppendFloat(Depth, float(X) * 1000.5f - float(Y));
    }

    return Rows;
}

// Whether the ZSTD tests' image decoded whole: A, ID and Z over 4 x 4 pixels, and C over 2 x 2 when it has one
static bool MatchesZstdImage(const FEXRImage& Image)
{
    TArray64<float> Alpha;
    TArray64<float> Ids;
    TArray64<float> Depth;
    OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(TEXT("A"))), Alpha);
    OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(TEXT("ID"))), Ids);
    OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(TEXT("Z"))), Depth);
    if (Alpha.Size() != 16 || Ids.Size() != 16 || Depth.Size() != 16)
    {
        return false;
    }

    for (int32 Y = 0; Y < 4; ++Y)
    {
        for (int32 X = 0; X < 4; ++X)
        {
            const int32 Index = Y * 4 + X;
            if (Alpha[Index] != float(X) * 0.25f + float(Y) || Ids[Index] != float(70000 * X + Y) || Depth[Index] != float(X) * 1000.5f - float(Y))
            {
                return false;
            }
        }
    }

    const int32 ChromaIndex = OpenEXR::FindChannel(Image, FString(TEXT("C")));
    if (ChromaIndex < 0)
    {
        return true;
    }

    TArray64<float> Chroma;
    OpenEXR::GetChannelFloats(Image, ChromaIndex, Chroma);
    return Chroma.Size() == 4 && Chroma[0] == 0.0f && Chroma[1] == -2.0f && Chroma[2] == -2.0f && Chroma[3] == -4.0f;
}

// The deep fixtures' samples, written by Fixtures/EXR/write_exr_deep_fixtures.py: (x + 2y) % 4 at each pixel, sample S holding these
static int32 GetDeepCount(int32 X, int32 Y)
{
    return (X + 2 * Y) % 4;
}

static float GetDeepValue(const CHAR_T* Channel, int32 X, int32 Y, int32 Sample)
{
    const FString Name(Channel);
    if (Name.Equals(TEXT("A")))
    {
        return float(Sample + 1) / 4.0f;
    }
    else if (Name.Equals(TEXT("R")))
    {
        return float((X + Sample) % 4) / 4.0f;
    }
    else if (Name.Equals(TEXT("G")))
    {
        return float((Y + Sample) % 4) / 4.0f;
    }
    else if (Name.Equals(TEXT("B")))
    {
        return float(Sample) / 4.0f;
    }
    else if (Name.Equals(TEXT("ID")))
    {
        return float(X * 100 + Y * 10 + Sample);
    }

    return 1.0f + 2.0f * float(Sample) + float(X % 3) / 4.0f;
}

// The deep fixtures' pixel composited as OpenEXR does: each sample adds what the alpha in front of it leaves
static float GetDeepComposite(const CHAR_T* Channel, int32 X, int32 Y)
{
    float Value = 0.0f;
    float Alpha = 0.0f;
    for (int32 Sample = 0; Sample < GetDeepCount(X, Y); ++Sample)
    {
        Value += (1.0f - Alpha) * GetDeepValue(Channel, X, Y, Sample);
        Alpha += (1.0f - Alpha) * GetDeepValue(TEXT("A"), X, Y, Sample);
    }

    return Value;
}

// Whether a deep fixture holds every sample it should, and flattens to their composite
static bool MatchesDeepFixture(const FEXRImage& Image)
{
    const FEXRLevel& Level = Image.Levels[0];
    for (int32 Pixel = 0; Pixel < Level.SampleCounts.Size(); ++Pixel)
    {
        if (int32(Level.SampleCounts[Pixel]) != GetDeepCount(Pixel % Level.Width, Pixel / Level.Width))
        {
            return false;
        }
    }

    FEXRImage Flat;
    FString   Error;
    if (!OpenEXR::Flatten(Image, Flat, Error))
    {
        return false;
    }

    for (const CHAR_T* Channel : { TEXT("A"), TEXT("B"), TEXT("G"), TEXT("ID"), TEXT("R"), TEXT("Z") })
    {
        TArray64<float> Samples;
        TArray64<float> Composites;
        OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(Channel)), Samples);
        OpenEXR::GetChannelFloats(Flat, OpenEXR::FindChannel(Flat, FString(Channel)), Composites);

        int32 Index = 0;
        for (int32 Pixel = 0; Pixel < Level.Width * Level.Height; ++Pixel)
        {
            const int32 X = Pixel % Level.Width;
            const int32 Y = Pixel / Level.Width;
            for (int32 Sample = 0; Sample < GetDeepCount(X, Y); ++Sample)
            {
                if (Index >= Samples.Size() || Samples[Index++] != GetDeepValue(Channel, X, Y, Sample))
                {
                    return false;
                }
            }

            if (Composites.Size() != Level.Width * Level.Height || Composites[Pixel] != GetDeepComposite(Channel, X, Y))
            {
                return false;
            }
        }

        if (Index != Samples.Size())
        {
            return false;
        }
    }

    return true;
}

// The level number the tests' ripmaps give GetTiledValue, different for every level across and down
static int32 GetRipmapLevelBase(int32 LevelX, int32 LevelY)
{
    return LevelX * 3 + LevelY * 5;
}

static void AddRipmapTile(int32 LevelX, int32 LevelY, int32 TileX, int32 TileY, int32 LevelWidth, int32 LevelHeight, int32 TileSize, TArray<FEXRWriter::FTile>& OutTiles)
{
    FEXRWriter::FTile& Tile = OutTiles.Emplace();
    Tile.TileX  = TileX;
    Tile.TileY  = TileY;
    Tile.LevelX = LevelX;
    Tile.LevelY = LevelY;

    for (int32 Y = TileY * TileSize; Y < Math::Min((TileY + 1) * TileSize, LevelHeight); ++Y)
    {
        for (int32 X = TileX * TileSize; X < Math::Min((TileX + 1) * TileSize, LevelWidth); ++X)
        {
            FEXRWriter::AppendHalf(Tile.Data, GetTiledValue(X, Y, 0, GetRipmapLevelBase(LevelX, LevelY)));
        }
    }
}

// A one-channel ripmap's tiles in the offset table's order, given its levels' widths across and heights down
static TArray<FEXRWriter::FTile> MakeRipmapTiles(const TArray<int32>& Widths, const TArray<int32>& Heights, int32 TileSize)
{
    TArray<FEXRWriter::FTile> Tiles;
    for (int32 LevelY = 0; LevelY < Heights.Size(); ++LevelY)
    {
        for (int32 LevelX = 0; LevelX < Widths.Size(); ++LevelX)
        {
            for (int32 TileY = 0; TileY * TileSize < Heights[LevelY]; ++TileY)
            {
                for (int32 TileX = 0; TileX * TileSize < Widths[LevelX]; ++TileX)
                {
                    AddRipmapTile(LevelX, LevelY, TileX, TileY, Widths[LevelX], Heights[LevelY], TileSize, Tiles);
                }
            }
        }
    }

    return Tiles;
}

// Whether the image stores exactly a ripmap's levels, row by row, with these widths across and heights down
static bool HasRipmapLevels(const FEXRImage& Image, const TArray<int32>& Widths, const TArray<int32>& Heights)
{
    if (Image.Levels.Size() != Widths.Size() * Heights.Size())
    {
        return false;
    }

    for (int32 Index = 0; Index < Image.Levels.Size(); ++Index)
    {
        const FEXRLevel& Level  = Image.Levels[Index];
        const int32      LevelX = Index % Widths.Size();
        const int32      LevelY = Index / Widths.Size();
        if (Level.LevelX != LevelX || Level.LevelY != LevelY || Level.Width != Widths[LevelX] || Level.Height != Heights[LevelY])
        {
            return false;
        }
    }

    return true;
}

bool OpenEXR_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Blender's uncompressed half and float files hold the image it was given"));
    {
        FEXRImage Half;
        FEXRImage Float;
        FString   Error;
        TEST_EXPECT(ReadFixture(TEXT("rgba_half_none.exr"), Half, Error) && Error.IsEmpty());
        TEST_EXPECT(Half.Levels.Size() == 1 && Half.Levels[0].Width == FIXTURE_WIDTH && Half.Levels[0].Height == FIXTURE_HEIGHT && Half.Header.Channels.Size() == 4);
        TEST_EXPECT(!Half.Header.Tiles.HasValue() && Half.Levels[0].LevelX == 0 && Half.Levels[0].LevelY == 0);
        TEST_EXPECT(Half.Header.Channels[0].Name.Equals(TEXT("A")) && Half.Header.Channels[3].Name.Equals(TEXT("R")) && Half.Header.Channels[0].Type == EEXRPixelType::Half);
        TEST_EXPECT(Half.Header.Compression == EEXRCompression::None && Half.Header.DataWindow.MaxX == FIXTURE_WIDTH - 1);
        TEST_EXPECT(MatchesFixture(Half, 1.0e-3f));

        TEST_EXPECT(ReadFixture(TEXT("rgba_float_none.exr"), Float, Error));
        TEST_EXPECT(Float.Header.Channels[0].Type == EEXRPixelType::Float && MatchesFixture(Float, 1.0e-6f));
    }

    TEST_SECTION(TEXT("RLE, ZIPS, ZIP, PIZ, ZSTD and HTJ2K files decode to the same samples as the uncompressed copy, in half and in float"));
    {
        const CHAR_T* Depths[] = { TEXT("half"), TEXT("float") };
        const CHAR_T* Codecs[] = { TEXT("rle"), TEXT("zips"), TEXT("zip"), TEXT("piz"), TEXT("zstd"), TEXT("htj2k"), TEXT("htj2k256") };
        for (const CHAR_T* Depth : Depths)
        {
            FEXRImage Uncompressed;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("rgba_%s_none.exr"), Depth), Uncompressed, Error));

            for (const CHAR_T* Codec : Codecs)
            {
                FEXRImage Compressed;
                const bool bRead = ReadFixture(*FString::Printf(TEXT("rgba_%s_%s.exr"), Depth, Codec), Compressed, Error);
                TEST_EXPECT(bRead && HasSameSamples(Uncompressed, Compressed));

                FEXRImage Grey;
                FEXRImage GreyUncompressed;
                TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("bw_%s_%s.exr"), Depth, Codec), Grey, Error) && ReadFixture(*FString::Printf(TEXT("bw_%s_none.exr"), Depth), GreyUncompressed, Error));
                TEST_EXPECT(Grey.Header.Channels.Size() == 3 && HasSameSamples(GreyUncompressed, Grey));
            }
        }
    }

    TEST_SECTION(TEXT("Noise, with more distinct values than PIZ's 14-bit wavelet takes, decodes the same in every lossless codec"));
    {
        const CHAR_T* Depths[] = { TEXT("half"), TEXT("float") };
        const CHAR_T* Codecs[] = { TEXT("rle"), TEXT("zips"), TEXT("zip"), TEXT("piz"), TEXT("zstd"), TEXT("htj2k"), TEXT("htj2k256") };
        for (const CHAR_T* Depth : Depths)
        {
            FEXRImage Uncompressed;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("noise_%s_none.exr"), Depth), Uncompressed, Error) && Uncompressed.Levels[0].Width == 256 && Uncompressed.Levels[0].Height == 32);

            for (const CHAR_T* Codec : Codecs)
            {
                FEXRImage Compressed;
                TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("noise_%s_%s.exr"), Depth, Codec), Compressed, Error) && HasSameSamples(Uncompressed, Compressed));
            }
        }
    }

    TEST_SECTION(TEXT("DWAA and DWAB decode close to the uncompressed copy, with the run-length coded alpha exact"));
    {
        const CHAR_T* Depths[] = { TEXT("half"), TEXT("float") };
        const CHAR_T* Codecs[] = { TEXT("dwaa"), TEXT("dwab") };
        for (const CHAR_T* Depth : Depths)
        {
            FEXRImage Uncompressed;
            FEXRImage GreyUncompressed;
            FEXRImage NoiseUncompressed;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("rgba_%s_none.exr"), Depth), Uncompressed, Error));
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("bw_%s_none.exr"), Depth), GreyUncompressed, Error));
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("noise_%s_none.exr"), Depth), NoiseUncompressed, Error));

            for (const CHAR_T* Codec : Codecs)
            {
                FEXRImage Lossy;
                FEXRImage GreyLossy;
                FEXRImage NoiseLossy;
                TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("rgba_%s_%s.exr"), Depth, Codec), Lossy, Error));
                TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("bw_%s_%s.exr"), Depth, Codec), GreyLossy, Error));
                TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("noise_%s_%s.exr"), Depth, Codec), NoiseLossy, Error));

                // Blender writes DWA at its default level, which keeps these within about 2%
                TEST_EXPECT(GetLargestDifference(Lossy, Uncompressed, TEXT("R")) < 0.05f && GetLargestDifference(Lossy, Uncompressed, TEXT("G")) < 0.05f);
                TEST_EXPECT(GetLargestDifference(Lossy, Uncompressed, TEXT("B")) < 0.05f && GetLargestDifference(GreyLossy, GreyUncompressed, TEXT("G")) < 0.05f);
                TEST_EXPECT(GetLargestDifference(NoiseLossy, NoiseUncompressed, TEXT("R")) < 0.05f);
                TEST_EXPECT(GetLargestDifference(Lossy, Uncompressed, TEXT("A")) == 0.0f && GetLargestDifference(NoiseLossy, NoiseUncompressed, TEXT("A")) == 0.0f);
            }
        }
    }

    TEST_SECTION(TEXT("DWA decodes as OpenEXR does, to the rounding of its inverse DCT"));
    {
        // Each *_openexr.exr is OpenEXR's own decode of the fixture, written by decode_with_openexr.py
        const CHAR_T* Names[] = { TEXT("rgba_half_dwaa"), TEXT("rgba_half_dwab"), TEXT("rgba_float_dwaa"), TEXT("bw_float_dwaa"), TEXT("noise_half_dwaa") };
        for (const CHAR_T* Name : Names)
        {
            FEXRImage Ours;
            FEXRImage Theirs;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("%s.exr"), Name), Ours, Error) && ReadFixture(*FString::Printf(TEXT("%s_openexr.exr"), Name), Theirs, Error));
            TEST_EXPECT(MatchesOpenEXRDecode(Ours, Theirs));
        }
    }

    TEST_SECTION(TEXT("PXR24 keeps halves exactly and floats to their top 24 bits, as OpenEXR decodes them"));
    {
        for (const CHAR_T* Name : { TEXT("rgba_half"), TEXT("bw_half"), TEXT("noise_half") })
        {
            FEXRImage Uncompressed;
            FEXRImage Compressed;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("%s_none.exr"), Name), Uncompressed, Error) && ReadFixture(*FString::Printf(TEXT("%s_pxr24.exr"), Name), Compressed, Error));
            TEST_EXPECT(Compressed.Header.Compression == EEXRCompression::PXR24 && HasSameSamples(Uncompressed, Compressed));
        }

        // Each *_openexr.exr is OpenEXR's own decode of the fixture, written by decode_with_openexr.py
        for (const CHAR_T* Name : { TEXT("rgba_float_pxr24"), TEXT("noise_float_pxr24") })
        {
            FEXRImage Ours;
            FEXRImage Theirs;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("%s.exr"), Name), Ours, Error) && ReadFixture(*FString::Printf(TEXT("%s_openexr.exr"), Name), Theirs, Error));
            TEST_EXPECT(HasSameValues(Ours, Theirs));
        }

        // A float keeps 15 of its 23 mantissa bits, rounded, so it moves by at most 2^-16 of itself
        FEXRImage Uncompressed;
        FEXRImage Compressed;
        FString   Error;
        TEST_EXPECT(ReadFixture(TEXT("noise_float_none.exr"), Uncompressed, Error) && ReadFixture(TEXT("noise_float_pxr24.exr"), Compressed, Error));
        for (const CHAR_T* Channel : { TEXT("R"), TEXT("G"), TEXT("B"), TEXT("A") })
        {
            TArray64<float> Values;
            TArray64<float> Originals;
            OpenEXR::GetChannelFloats(Compressed, OpenEXR::FindChannel(Compressed, FString(Channel)), Values);
            OpenEXR::GetChannelFloats(Uncompressed, OpenEXR::FindChannel(Uncompressed, FString(Channel)), Originals);
            TEST_EXPECT(Values.Size() == Originals.Size() && !Values.IsEmpty());

            bool bClose = true;
            for (int32 Index = 0; Index < Math::Min(Values.Size(), Originals.Size()); ++Index)
            {
                bClose = bClose && Math::Abs(Values[Index] - Originals[Index]) <= Math::Abs(Originals[Index]) / 65536.0f;
            }

            TEST_EXPECT(bClose);
        }
    }

    TEST_SECTION(TEXT("B44 and B44A decode as OpenEXR does, partial blocks and B44A's flat blocks included"));
    {
        for (const CHAR_T* Name : { TEXT("rgba_half_b44"), TEXT("rgba_half_b44a"), TEXT("noise_half_b44"), TEXT("noise_half_b44a"), TEXT("bw_half_b44a") })
        {
            FEXRImage Ours;
            FEXRImage Theirs;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("%s.exr"), Name), Ours, Error) && ReadFixture(*FString::Printf(TEXT("%s_openexr.exr"), Name), Theirs, Error));
            TEST_EXPECT(HasSameValues(Ours, Theirs));
        }

        // B44 keeps each block within a few steps of its values, and the gradients here stay well within 1%
        FEXRImage Uncompressed;
        FEXRImage Lossy;
        FString   Error;
        TEST_EXPECT(ReadFixture(TEXT("rgba_half_none.exr"), Uncompressed, Error) && ReadFixture(TEXT("rgba_half_b44.exr"), Lossy, Error));
        TEST_EXPECT(GetLargestDifference(Lossy, Uncompressed, TEXT("R")) < 0.01f && GetLargestDifference(Lossy, Uncompressed, TEXT("G")) < 0.01f);
    }

    TEST_SECTION(TEXT("A B44A flat block in a channel marked linear comes back through OpenEXR's log curve, and stays as stored in another"));
    {
        // Each 4 x 1 channel is one flat block holding e as a half, 0x4170, in B44's sortable order with its sign bit set
        FEXRWriter Writer;
        Writer.SetCompression(EEXRCompression::B44A);
        Writer.AddChannel("L", EEXRPixelType::Half, 1, 1, true);
        Writer.AddChannel("N", EEXRPixelType::Half);

        TArray<TArray<uint8>> Chunks;
        Chunks.Emplace() = { 0xC1, 0x70, 0xFC, 0xC1, 0x70, 0xFC };

        FEXRImage Image;
        FString   Error;
        TEST_EXPECT(ReadBytes(Writer.Write(0, 0, 3, 0, 0, Chunks), Image, Error) && Error.IsEmpty());

        TArray64<float> Linear;
        TArray64<float> Stored;
        OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(TEXT("L"))), Linear);
        OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(TEXT("N"))), Stored);
        TEST_EXPECT(Linear.Size() == 4 && Linear[0] == 8.0f && Linear[3] == 8.0f && Image.Header.Channels[0].bLinear);
        TEST_EXPECT(Stored.Size() == 4 && Stored[0] == 2.71875f && Stored[3] == 2.71875f);
    }

    TEST_SECTION(TEXT("ZSTD chunks laid out as OpenEXR 3.5's encoder does decode, with and without differences, subsampled, uint and tiled"));
    {
        // OpenEXR writes images in format 2, with differences, as the *_zstd.exr fixtures are; these add format 1, which it keeps for deep
        // data, and the subsampled and uint channels the fixtures lack. ZSTD holds one line per chunk; a tile holds all its lines in one,
        // its 2-byte rows for every line before its 4-byte rows
        for (bool bDelta : { false, true })
        {
            FEXRWriter Writer;
            Writer.SetCompression(EEXRCompression::ZSTD);
            Writer.AddChannel("A", EEXRPixelType::Half);
            Writer.AddChannel("C", EEXRPixelType::Half, 2, 2);
            Writer.AddChannel("ID", EEXRPixelType::UInt);
            Writer.AddChannel("Z", EEXRPixelType::Float);

            TArray<TArray<uint8>> Chunks;
            for (int32 Y = 0; Y < 4; ++Y)
            {
                Chunks.Add(MakeZstdChunk({ MakeZstdRows(Y, false) }, { 2, 2, 4, 4 }, bDelta));
            }

            FEXRImage Image;
            FString   Error;
            TEST_EXPECT(ReadBytes(Writer.Write(0, 0, 3, 3, 0, Chunks), Image, Error) && Error.IsEmpty() && MatchesZstdImage(Image));

            FEXRWriter TiledWriter;
            TiledWriter.SetCompression(EEXRCompression::ZSTD);
            TiledWriter.AddChannel("A", EEXRPixelType::Half);
            TiledWriter.AddChannel("ID", EEXRPixelType::UInt);
            TiledWriter.AddChannel("Z", EEXRPixelType::Float);

            TArray<FEXRWriter::FTile> Tiles;
            Tiles.Emplace().Data = MakeZstdChunk({ MakeZstdRows(0, true), MakeZstdRows(1, true), MakeZstdRows(2, true), MakeZstdRows(3, true) }, { 2, 4, 4 }, bDelta);
            TEST_EXPECT(ReadBytes(TiledWriter.WriteTiled(0, 0, 3, 3, 4, 4, 0, Tiles), Image, Error) && Error.IsEmpty() && MatchesZstdImage(Image));

            // A format OpenEXR doesn't write is refused
            Tiles[0].Data[8] = 3;
            TEST_EXPECT(!ReadBytes(TiledWriter.WriteTiled(0, 0, 3, 3, 4, 4, 0, Tiles), Image, Error) && Error.Contains(TEXT("ZSTD")));
        }
    }

    TEST_SECTION(TEXT("LJ2K decodes as OpenEXR does: RGB through the irreversible wavelet, colour transform and lookup table, padded, the rest exactly, and OpenEXR 3.5.0's form"));
    {
        // Each *_openexr.exr is OpenEXR 3.5's own decode of the fixture, in the same pixel types, written by write_exr_recompressed_fixtures.py;
        // the legacy ones were written by OpenEXR 3.5.1, and the range ones go up to their type's highest value
        for (const CHAR_T* Name : { TEXT("rgba_float_lj2k"), TEXT("bw_float_lj2k"), TEXT("noise_half_lj2k"), TEXT("noise_float_lj2k"), TEXT("tiled_noise_half_lj2k"),
            TEXT("tiled_noise_float_lj2k"), TEXT("range_half_lj2k"), TEXT("range_float_lj2k"), TEXT("noise_half_lj2k_legacy"), TEXT("rgba_float_lj2k_legacy"),
            TEXT("range_half_lj2k_legacy"), TEXT("range_float_lj2k_legacy") })
        {
            FEXRImage Ours;
            FEXRImage Theirs;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("%s.exr"), Name), Ours, Error) && ReadFixture(*FString::Printf(TEXT("%s_openexr.exr"), Name), Theirs, Error));
            TEST_EXPECT(Ours.Header.Compression == EEXRCompression::LJ2K && HasSameSamples(Ours, Theirs));
        }

        // The noise loses up to about 0.2 in RGB, its alpha nothing
        FEXRImage Uncompressed;
        FEXRImage Lossy;
        FString   Error;
        TEST_EXPECT(ReadFixture(TEXT("noise_float_none.exr"), Uncompressed, Error) && ReadFixture(TEXT("noise_float_lj2k.exr"), Lossy, Error));
        TEST_EXPECT(GetLargestDifference(Lossy, Uncompressed, TEXT("R")) > 0.0f && GetLargestDifference(Lossy, Uncompressed, TEXT("R")) < 0.25f);
        TEST_EXPECT(GetLargestDifference(Lossy, Uncompressed, TEXT("A")) == 0.0f);
    }

    TEST_SECTION(TEXT("A multi-part file reads every part, scanline and tiled, and its pictures are the default view's, across parts and layers"));
    {
        // Parts left and right are the two views, diffuse a tiled part of diffuse.R, G and B, and depth has no colour
        FEXRFile File;
        FString  Error;
        TEST_EXPECT(ReadFixtureFile(TEXT("multipart_views.exr"), File, Error) && Error.IsEmpty() && File.Parts.Size() == 4);
        TEST_EXPECT(File.Parts.Size() == 4 && File.Parts[0].Header.Name.Equals(TEXT("left")) && File.Parts[0].Header.View.Equals(TEXT("left")));
        TEST_EXPECT(File.Parts.Size() == 4 && File.Parts[2].Header.Type == EEXRPartType::Tiled && File.Parts[2].Header.Tiles.HasValue());
        TEST_EXPECT(File.Parts.Size() == 4 && File.Parts[3].Header.Name.Equals(TEXT("depth")) && File.Parts[0].Header.Compression == EEXRCompression::ZIP);

        const TArray<FEXRLayer> Layers = OpenEXR::FindLayers(File);
        TEST_EXPECT(Layers.Size() == 2 && Layers[0].PartIndex == 0 && Layers[0].Name.IsEmpty() && Layers[1].PartIndex == 2 && Layers[1].Name.Equals(TEXT("diffuse")));

        TArray64<float> Colors;
        for (int32 Index = 0; Index < Layers.Size(); ++Index)
        {
            OpenEXR::GetLayerColors(File, Layers[Index], 0, Colors);
            TEST_EXPECT(MatchesStructurePicture(Colors, 20, 12, Index == 0 ? 0 : 2));
        }

        FEXRLayer Right;
        Right.PartIndex = 1;
        Right.Red       = OpenEXR::FindChannel(File.Parts[1], FString(TEXT("R")));
        Right.Green     = OpenEXR::FindChannel(File.Parts[1], FString(TEXT("G")));
        Right.Blue      = OpenEXR::FindChannel(File.Parts[1], FString(TEXT("B")));
        OpenEXR::GetLayerColors(File, Right, 0, Colors);
        TEST_EXPECT(MatchesStructurePicture(Colors, 20, 12, 1));
    }

    TEST_SECTION(TEXT("A multi-view part keeps its default view's channels, a layer's with it, and leaves the other view's"));
    {
        FEXRFile File;
        FString  Error;
        TEST_EXPECT(ReadFixtureFile(TEXT("multiview_single.exr"), File, Error) && File.Parts.Size() == 1);
        TEST_EXPECT(File.Parts.Size() == 1 && File.Parts[0].Header.Views.Size() == 2 && File.Parts[0].Header.Views[0].Equals(TEXT("left")));

        // The unnamed layer's picture 0, albedo's 5 (the default view's alone) and spec's 3
        const TArray<FEXRLayer> Layers = OpenEXR::FindLayers(File);
        TEST_EXPECT(Layers.Size() == 3 && Layers[0].Name.IsEmpty() && Layers[1].Name.Equals(TEXT("albedo")) && Layers[2].Name.Equals(TEXT("spec")));

        TArray64<float> Colors;
        const int32     Pictures[] = { 0, 5, 3 };
        for (int32 Index = 0; Index < Layers.Size() && Layers.Size() == 3; ++Index)
        {
            OpenEXR::GetLayerColors(File, Layers[Index], 0, Colors);
            TEST_EXPECT(MatchesStructurePicture(Colors, 20, 12, Pictures[Index]));
        }
    }

    TEST_SECTION(TEXT("Another view's pictures: its own part, or its channels named with it, beside a part of no view, and not the default view's channels"));
    {
        FEXRFile Parts;
        FEXRFile Single;
        FString  Error;
        TEST_EXPECT(ReadFixtureFile(TEXT("multipart_views.exr"), Parts, Error) && ReadFixtureFile(TEXT("multiview_single.exr"), Single, Error));
        TEST_EXPECT(OpenEXR::GetViews(Parts) == TArray<FString>({ FString(TEXT("left")), FString(TEXT("right")) }) && OpenEXR::GetViews(Single).Size() == 2);

        // multipart_views: the right part's picture 1 and diffuse's 2; multiview_single: right.R, G, B's 1 and spec.right's 4, without the
        // default view's albedo
        const TArray<FEXRLayer> PartLayers   = OpenEXR::FindLayers(Parts, FString(TEXT("right")));
        const TArray<FEXRLayer> SingleLayers = OpenEXR::FindLayers(Single, FString(TEXT("right")));
        TEST_EXPECT(PartLayers.Size() == 2 && PartLayers[0].PartIndex == 1 && PartLayers[1].Name.Equals(TEXT("diffuse")));
        TEST_EXPECT(SingleLayers.Size() == 2 && SingleLayers[0].Name.IsEmpty() && SingleLayers[1].Name.Equals(TEXT("spec")));
        TArray64<float> Colors;
        const int32     PartPictures[]   = { 1, 2 };
        const int32     SinglePictures[] = { 1, 4 };
        for (int32 Index = 0; Index < 2 && PartLayers.Size() == 2 && SingleLayers.Size() == 2; ++Index)
        {
            OpenEXR::GetLayerColors(Parts, PartLayers[Index], 0, Colors);
            TEST_EXPECT(MatchesStructurePicture(Colors, 20, 12, PartPictures[Index]));
            OpenEXR::GetLayerColors(Single, SingleLayers[Index], 0, Colors);
            TEST_EXPECT(MatchesStructurePicture(Colors, 20, 12, SinglePictures[Index]));
        }

        // Asking for the default view by name finds what not naming one does
        TEST_EXPECT(OpenEXR::FindLayers(Single, FString(TEXT("left"))).Size() == OpenEXR::FindLayers(Single).Size());
    }

    TEST_SECTION(TEXT("Luminance with chroma at half resolution becomes RGB exactly as OpenEXR's RGBA reader makes it, alpha and primaries included"));
    {
        // Each *_openexr.exr is what OpenImageIO, through OpenEXR's RgbaInputFile, made of the fixture, written by decode_with_openimageio.py
        for (const CHAR_T* Name : { TEXT("yc_rec709"), TEXT("yc_aces_alpha") })
        {
            FEXRFile  File;
            FEXRImage Theirs;
            FString   Error;
            TEST_EXPECT(ReadFixtureFile(*FString::Printf(TEXT("%s.exr"), Name), File, Error) && ReadFixture(*FString::Printf(TEXT("%s_openexr.exr"), Name), Theirs, Error));

            const TArray<FEXRLayer> Layers = OpenEXR::FindLayers(File);
            TEST_EXPECT(Layers.Size() == 1 && Layers[0].Luminance >= 0 && Layers[0].RedChroma >= 0 && Layers[0].BlueChroma >= 0 && Layers[0].Red < 0);

            TArray64<float> Colors;
            if (Layers.Size() == 1)
            {
                OpenEXR::GetLayerColors(File, Layers[0], 0, Colors);
            }

            // Without an alpha, the reference has none and the colours are opaque
            int32 NumDifferent = 0;
            for (int32 Channel = 0; Channel < 4; ++Channel)
            {
                const int32   Index = OpenEXR::FindChannel(Theirs, FString(TEXT("RGBA") + Channel, 1));
                TArray64<float> Values;
                if (Index >= 0)
                {
                    OpenEXR::GetChannelFloats(Theirs, Index, Values);
                }
                else
                {
                    Values.Reset(Colors.Size() / 4, 1.0f);
                }

                TEST_EXPECT(Values.Size() * 4 == Colors.Size() && !Values.IsEmpty());
                for (int32 Pixel = 0; Pixel < Values.Size() && Values.Size() * 4 == Colors.Size(); ++Pixel)
                {
                    NumDifferent += Colors[Pixel * 4 + Channel] != Values[Pixel] ? 1 : 0;
                }
            }

            TEST_EXPECT(NumDifferent == 0);
        }
    }

    TEST_SECTION(TEXT("Chromaticities, adopted neutrals, windows and environment maps are read from the header"));
    {
        FEXRImage Image;
        FString   Error;
        TEST_EXPECT(ReadFixture(TEXT("chromaticities_aces.exr"), Image, Error) && Image.Header.Chromaticities.HasValue() && Image.Header.AdoptedNeutral.HasValue());
        TEST_EXPECT(Image.Header.Chromaticities.HasValue() && Image.Header.Chromaticities.GetValue().Red.X == 0.7347f && Image.Header.Chromaticities.GetValue().White.Y == 0.33767f);

        // ACES AP0 to Rec. 709 through Bradford from D60 to D65, as colour pipelines publish it: AP0's red is (2.52169, -0.27648, -0.01538)
        FMatrix3 FromAces;
        TEST_EXPECT(OpenEXR::GetRec709Matrix(Image.Header, FromAces));
        TEST_EXPECT(Math::Abs(FromAces.M[0][0] - 2.52169f) < 1.0e-3f && Math::Abs(FromAces.M[0][1] + 0.27648f) < 1.0e-3f && Math::Abs(FromAces.M[0][2] + 0.01538f) < 1.0e-3f);
        TEST_EXPECT(Math::Abs(FromAces.M[1][0] + 1.13413f) < 1.0e-3f && Math::Abs(FromAces.M[2][2] - 1.16835f) < 1.0e-3f);

        // XYZ without an adopted neutral converts colorimetrically: D65's XYZ is Rec. 709's white
        TEST_EXPECT(ReadFixture(TEXT("chromaticities_xyz.exr"), Image, Error) && !Image.Header.AdoptedNeutral.HasValue());
        FMatrix3 FromXYZ;
        TEST_EXPECT(OpenEXR::GetRec709Matrix(Image.Header, FromXYZ));
        const FVector3 White = FromXYZ * FVector3(0.950456f, 1.0f, 1.089058f);
        TEST_EXPECT(Math::Abs(White.X - 1.0f) < 1.0e-3f && Math::Abs(White.Y - 1.0f) < 1.0e-3f && Math::Abs(White.Z - 1.0f) < 1.0e-3f);
        TEST_EXPECT(ReadFixture(TEXT("rgba_half_none.exr"), Image, Error) && OpenEXR::GetRec709Matrix(Image.Header, FromXYZ) && FromXYZ == FMatrix3::Identity());

        TEST_EXPECT(ReadFixture(TEXT("envmap_cube.exr"), Image, Error) && Image.Header.EnvMap.HasValue() && Image.Header.EnvMap.GetValue() == EEXREnvMap::Cube);
        TEST_EXPECT(ReadFixture(TEXT("windows_outside.exr"), Image, Error) && Image.Header.DataWindow.MinX == -2 && Image.Header.DisplayWindow.MaxX == 7);
        TEST_EXPECT(Image.Levels.Size() == 1 && Image.Levels[0].Width == 12 && Image.Levels[0].Height == 8);
    }

    TEST_SECTION(TEXT("Deep scanline and tiled files hold every sample OpenEXR wrote, and flatten as OpenEXR composites them"));
    {
        for (const CHAR_T* Name : { TEXT("deep_scanline_none"), TEXT("deep_scanline_zips"), TEXT("deep_tiled_none"), TEXT("deep_tiled_zips") })
        {
            FEXRImage Image;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("%s.exr"), Name), Image, Error) && Error.IsEmpty());

            const bool bTiled = FString(Name).Contains(TEXT("tiled"));
            TEST_EXPECT(Image.Header.Type == (bTiled ? EEXRPartType::DeepTiled : EEXRPartType::DeepScanline) && Image.Header.DataWindow.MinX == 3);
            TEST_EXPECT(Image.Levels.Size() == 1 && Image.Levels[0].Width == 11 && Image.Levels[0].Height == 7 && MatchesDeepFixture(Image));
        }
    }

    TEST_SECTION(TEXT("Deep ZIP chunks hold 16 lines and ZSTD chunks one, and samples stored back to front still composite front to back"));
    {
        // 3 x 2 pixels of half A and float Z, holding 1, 0, 2 and 3, 1, 0 samples; the pixel with three stores them furthest first
        const int32 Counts[6] = { 1, 0, 2, 3, 1, 0 };
        TArray<TArray<uint8>> Tables[2];
        TArray<TArray<uint8>> Lines;
        for (int32 Y = 0; Y < 2; ++Y)
        {
            TArray<uint8>& Table  = Tables[0].Emplace();
            TArray<uint8>& Alphas = Lines.Emplace();
            TArray<uint8>  Depths;
            int32          Total = 0;
            for (int32 X = 0; X < 3; ++X)
            {
                const int32 Count = Counts[Y * 3 + X];
                for (int32 Sample = 0; Sample < Count; ++Sample)
                {
                    const bool bBackToFront = Count == 3;
                    FEXRWriter::AppendHalf(Alphas, 0.5f);
                    FEXRWriter::AppendFloat(Depths, float(bBackToFront ? Count - Sample : Sample + 1) + float(X));
                }

                Total += Count;
                FEXRWriter::AppendInt(Table, Total);
            }

            Lines.Add(Depths);
        }

        FEXRWriter Writer;
        Writer.AddChannel("A", EEXRPixelType::Half);
        Writer.AddChannel("Z", EEXRPixelType::Float);

        // ZIP: both lines in one chunk, stored as they are since that's no bigger
        TArray<uint8> Table = Tables[0][0];
        Table.Append(Tables[0][1]);
        TArray<uint8> Samples;
        for (const TArray<uint8>& Line : Lines)
        {
            Samples.Append(Line);
        }

        // ZSTD: a line to a chunk, the count table as one 32-bit channel and the samples, every channel with the line's count, in OpenEXR's
        // sorted format without differences, as it writes deep data
        TArray<TArray<uint8>> ZstdTables;
        TArray<TArray<uint8>> ZstdSamples;
        TArray<uint64>        ZstdSizes;
        for (int32 Y = 0; Y < 2; ++Y)
        {
            ZstdTables.Add(MakeZstdChunk({ { Tables[0][Y] } }, { 4 }, false));
            ZstdSamples.Add(MakeZstdChunk({ { Lines[Y * 2], Lines[Y * 2 + 1] } }, { 2, 4 }, false));
            ZstdSizes.Add(uint64(Lines[Y * 2].Size() + Lines[Y * 2 + 1].Size()));
        }

        for (int32 Variant = 0; Variant < 2; ++Variant)
        {
            Writer.SetCompression(Variant == 0 ? EEXRCompression::ZIP : EEXRCompression::ZSTD);
            const TArray<uint8> Bytes = Variant == 0 ? Writer.WriteDeep(0, 0, 2, 1, 16, { Table }, { Samples }, { uint64(Samples.Size()) }) :
                                                       Writer.WriteDeep(0, 0, 2, 1, 1, ZstdTables, ZstdSamples, ZstdSizes);

            FEXRImage Image;
            FString   Error;
            TEST_EXPECT(ReadBytes(Bytes, Image, Error) && Error.IsEmpty() && Image.Header.Type == EEXRPartType::DeepScanline);
            TEST_EXPECT(Image.Levels.Size() == 1 && Image.Levels[0].SampleCounts.Size() == 6 && Image.Levels[0].SampleCounts[3] == 3 && Image.Levels[0].SampleCounts[5] == 0);

            TArray64<float> Depths;
            OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(TEXT("Z"))), Depths);
            TEST_EXPECT(Depths.Size() == 7 && Depths[0] == 1.0f && Depths[1] == 3.0f && Depths[3] == 3.0f && Depths[5] == 1.0f && Depths[6] == 2.0f);

            // Deep samples are premultiplied, so each adds what the alpha in front of it leaves: sorted, the furthest-first pixel's Z 1, 2 and 3 at
            // alpha 0.5 each composite to 1 + 0.5 * 2 + 0.25 * 3, where as stored they would make 4.25
            FEXRImage Flat;
            TEST_EXPECT(OpenEXR::Flatten(Image, Flat, Error));
            TArray64<float> Flattened;
            OpenEXR::GetChannelFloats(Flat, OpenEXR::FindChannel(Flat, FString(TEXT("Z"))), Flattened);
            TEST_EXPECT(Flattened.Size() == 6 && Flattened[3] == 2.75f && Flattened[1] == 0.0f && Flattened[0] == 1.0f && Flattened[2] == 5.0f);
        }
    }

    TEST_SECTION(TEXT("Tiled files hold every level OpenEXR wrote, with one level or mipmaps rounding down or up, in every lossless codec"));
    {
        // 69 x 37 halves to 34 x 18, 17 x 9, 8 x 4, 4 x 2, 2 x 1 and 1 x 1 rounding down, and to 35 x 19, 18 x 10, 9 x 5, 5 x 3, 3 x 2, 2 x 1
        // and 1 x 1 rounding up
        const int32 OneLevel[]    = { 69, 37 };
        const int32 RoundedDown[] = { 69, 37, 34, 18, 17, 9, 8, 4, 4, 2, 2, 1, 1, 1 };
        const int32 RoundedUp[]   = { 69, 37, 35, 19, 18, 10, 9, 5, 5, 3, 3, 2, 2, 1, 1, 1 };

        for (const CHAR_T* Codec : { TEXT("none"), TEXT("zip"), TEXT("zstd"), TEXT("htj2k256") })
        {
            FEXRImage Image;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("tiled_one_%s.exr"), Codec), Image, Error) && Error.IsEmpty());

            const FEXRTileDesc* Tiles = Image.Header.Tiles.TryGetValue();
            TEST_EXPECT(Tiles && Tiles->Width == 32 && Tiles->Height == 16 && Tiles->LevelMode == EEXRLevelMode::OneLevel && Image.Header.DataWindow.MinX == -3);
            TEST_EXPECT(HasMipLevels(Image, OneLevel, 1) && MatchesTiledFixture(Image));
        }

        for (const CHAR_T* Codec : { TEXT("none"), TEXT("rle"), TEXT("zips"), TEXT("zip"), TEXT("piz") })
        {
            FEXRImage Image;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("tiled_mipdown_%s.exr"), Codec), Image, Error) && Error.IsEmpty());

            const FEXRTileDesc* Tiles = Image.Header.Tiles.TryGetValue();
            TEST_EXPECT(Tiles && Tiles->LevelMode == EEXRLevelMode::Mipmap && Tiles->Rounding == EEXRLevelRounding::Down);
            TEST_EXPECT(HasMipLevels(Image, RoundedDown, 7) && MatchesTiledFixture(Image));
        }

        for (const CHAR_T* Codec : { TEXT("none"), TEXT("zip"), TEXT("piz") })
        {
            FEXRImage Image;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("tiled_mipup_%s.exr"), Codec), Image, Error) && Error.IsEmpty());

            const FEXRTileDesc* Tiles = Image.Header.Tiles.TryGetValue();
            TEST_EXPECT(Tiles && Tiles->LevelMode == EEXRLevelMode::Mipmap && Tiles->Rounding == EEXRLevelRounding::Up);
            TEST_EXPECT(HasMipLevels(Image, RoundedUp, 8) && MatchesTiledFixture(Image));
            TEST_EXPECT(OpenEXR::FindLevel(Image, 7, 7) == 7 && OpenEXR::FindLevel(Image, 1, 0) == -1);
        }
    }

    TEST_SECTION(TEXT("Tiled DWAA and DWAB mipmaps decode as OpenEXR does, their float Z losslessly"));
    {
        for (const CHAR_T* Codec : { TEXT("dwaa"), TEXT("dwab") })
        {
            FEXRImage Ours;
            FEXRImage Theirs;
            FString   Error;
            TEST_EXPECT(ReadFixture(*FString::Printf(TEXT("tiled_mipdown_%s.exr"), Codec), Ours, Error) && ReadFixture(*FString::Printf(TEXT("tiled_mipdown_%s_openexr.exr"), Codec), Theirs, Error));
            TEST_EXPECT(MatchesOpenEXRDecode(Ours, Theirs) && MatchesTiledChannel(Ours, 3, [](const FEXRLevel& Level) { return Level.LevelX; }));
        }
    }

    TEST_SECTION(TEXT("Ripmaps rounding down and up hold every level across and down, whatever order the file stores their tiles in"));
    {
        // 13 x 6 pixels in 4 x 4 tiles: 13, 6, 3 and 1 across and 6, 3 and 1 down rounding down, or 13, 7, 4, 2 and 1 across and 6, 3, 2 and 1
        // down rounding up
        const TArray<int32> Widths[2]  = { { 13, 6, 3, 1 }, { 13, 7, 4, 2, 1 } };
        const TArray<int32> Heights[2] = { { 6, 3, 1 }, { 6, 3, 2, 1 } };
        const auto          LevelBase  = [](const FEXRLevel& Level) { return GetRipmapLevelBase(Level.LevelX, Level.LevelY); };
        for (int32 Rounding = 0; Rounding < 2; ++Rounding)
        {
            FEXRWriter Writer;
            Writer.AddChannel("R", EEXRPixelType::Half);

            const TArray<FEXRWriter::FTile> Tiles = MakeRipmapTiles(Widths[Rounding], Heights[Rounding], 4);
            TArray<uint8>                   Bytes = Writer.WriteTiled(2, -1, 14, 4, 4, 4, static_cast<uint8>(2 | (Rounding << 4)), Tiles);

            FEXRImage Image;
            FString   Error;
            TEST_EXPECT(ReadBytes(Bytes, Image, Error) && Error.IsEmpty());
            TEST_EXPECT(HasRipmapLevels(Image, Widths[Rounding], Heights[Rounding]) && MatchesTiledChannel(Image, 0, LevelBase));
            TEST_EXPECT(OpenEXR::FindLevel(Image, Widths[Rounding].Size() - 1, 1) == Widths[Rounding].Size() * 2 - 1 && OpenEXR::FindLevel(Image, Widths[Rounding].Size(), 0) == -1);

            // An unfinished offset table is rebuilt from the tiles
            int32 ChunkBytes = 0;
            for (const FEXRWriter::FTile& Tile : Tiles)
            {
                ChunkBytes += 20 + Tile.Data.Size();
            }

            const int32 TableStart = Bytes.Size() - ChunkBytes - Tiles.Size() * 8;
            for (int32 Byte = TableStart; Byte < TableStart + Tiles.Size() * 8; ++Byte)
            {
                Bytes[Byte] = 0;
            }

            TEST_EXPECT(ReadBytes(Bytes, Image, Error) && HasRipmapLevels(Image, Widths[Rounding], Heights[Rounding]) && MatchesTiledChannel(Image, 0, LevelBase));
        }
    }

    TEST_SECTION(TEXT("A compression OpenEXR doesn't define is refused by its number"));
    {
        FEXRImage Image;
        FString   Error;
        FEXRWriter Writer;
        Writer.SetCompression(static_cast<EEXRCompression>(14));
        Writer.AddChannel("Y", EEXRPixelType::Half);

        TArray<TArray<uint8>> Lines;
        FEXRWriter::AppendHalf(Lines.Emplace(), 1.0f);
        TEST_EXPECT(!ReadBytes(Writer.Write(0, 0, 0, 0, 0, Lines), Image, Error) && Error.Contains(TEXT("14")));
    }

    TEST_SECTION(TEXT("Luminance, unsigned and subsampled channels in a data window away from the origin"));
    {
        // Y half, ID uint, and a chroma channel at half resolution in both directions, over x 4..7 and y -2..1
        FEXRWriter Writer;
        Writer.AddChannel("C", EEXRPixelType::Half, 2, 2);
        Writer.AddChannel("ID", EEXRPixelType::UInt);
        Writer.AddChannel("Y", EEXRPixelType::Half);

        TArray<TArray<uint8>> Lines;
        for (int32 Y = -2; Y <= 1; ++Y)
        {
            TArray<uint8>& Line = Lines.Emplace();
            if (Y % 2 == 0)
            {
                FEXRWriter::AppendHalf(Line, 0.5f + float(Y));
                FEXRWriter::AppendHalf(Line, 0.75f + float(Y));
            }

            for (int32 X = 4; X <= 7; ++X)
            {
                FEXRWriter::AppendInt(Line, 1000000 + X * 10 + (Y + 2));
            }

            for (int32 X = 4; X <= 7; ++X)
            {
                FEXRWriter::AppendHalf(Line, float(X) * 0.125f + float(Y));
            }
        }

        FEXRImage Image;
        FString   Error;
        TEST_CHECK(ReadBytes(Writer.Write(4, -2, 7, 1, 0, Lines), Image, Error) && Error.IsEmpty() && Image.Levels.Size() == 1);
        TEST_EXPECT(Image.Levels[0].Width == 4 && Image.Levels[0].Height == 4 && Image.Header.DataWindow.MinY == -2);

        TArray64<float> Luminance;
        TArray64<float> Chroma;
        TArray64<float> Ids;
        OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(TEXT("Y"))), Luminance);
        OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(TEXT("C"))), Chroma);
        OpenEXR::GetChannelFloats(Image, OpenEXR::FindChannel(Image, FString(TEXT("ID"))), Ids);

        TEST_EXPECT(Luminance.Size() == 16 && Luminance[0] == 0.5f - 2.0f && Luminance[15] == 7.0f * 0.125f + 1.0f);
        TEST_EXPECT(Chroma.Size() == 4 && Chroma[0] == -1.5f && Chroma[1] == -1.25f && Chroma[2] == 0.5f && Chroma[3] == 0.75f);
        TEST_EXPECT(Ids.Size() == 16 && Ids[0] == 1000040.0f && Ids[15] == 1000073.0f);
        TEST_EXPECT(OpenEXR::FindChannel(Image, FString(TEXT("R"))) == -1);
    }

    TEST_SECTION(TEXT("An unfinished offset table is rebuilt from the chunks"));
    {
        FEXRWriter Writer;
        Writer.AddChannel("Y", EEXRPixelType::Half);

        TArray<TArray<uint8>> Lines;
        for (int32 Y = 0; Y < 3; ++Y)
        {
            FEXRWriter::AppendHalf(Lines.Emplace(), float(Y));
        }

        TArray<uint8> Bytes = Writer.Write(0, 0, 0, 2, 0, Lines);
        const int32 TableStart = Bytes.Size() - 3 * (8 + 2) - 3 * 8;
        for (int32 Byte = TableStart + 8; Byte < TableStart + 24; ++Byte)
        {
            Bytes[Byte] = 0;
        }

        FEXRImage Image;
        FString   Error;
        TEST_EXPECT(ReadBytes(Bytes, Image, Error));

        TArray64<float> Values;
        OpenEXR::GetChannelFloats(Image, 0, Values);
        TEST_EXPECT(Values.Size() == 3 && Values[0] == 0.0f && Values[1] == 1.0f && Values[2] == 2.0f);
    }

    TEST_SECTION(TEXT("Parts and deep data that don't name their type are refused, and damaged files with what is wrong"));
    {
        FEXRWriter Writer;
        Writer.AddChannel("Y", EEXRPixelType::Half);

        TArray<TArray<uint8>> Lines;
        FEXRWriter::AppendHalf(Lines.Emplace(), 1.0f);

        FEXRImage Image;
        FString   Error;
        TEST_EXPECT(!ReadBytes(Writer.Write(0, 0, 0, 0, 0x1000, Lines), Image, Error) && Error.Contains(TEXT("part ")));
        TEST_EXPECT(!ReadBytes(Writer.Write(0, 0, 0, 0, 0x800, Lines), Image, Error) && Error.Contains(TEXT("type")));
        TEST_EXPECT(!ReadBytes(Writer.Write(0, 0, 0, 0, 0x200, Lines), Image, Error) && Error.Contains(TEXT("tiles attribute")));

        // A tile of a level a one-level file doesn't have, and a subsampled channel, which tiles can't hold
        TArray<FEXRWriter::FTile> Tiles;
        FEXRWriter::FTile& Tile = Tiles.Emplace();
        Tile.LevelX = 1;
        Tile.LevelY = 1;
        FEXRWriter::AppendHalf(Tile.Data, 1.0f);
        TEST_EXPECT(!ReadBytes(Writer.WriteTiled(0, 0, 0, 0, 1, 1, 0, Tiles), Image, Error) && Error.Contains(TEXT("isn't valid")));

        Tiles[0].LevelX = 0;
        Tiles[0].LevelY = 0;
        TEST_EXPECT(ReadBytes(Writer.WriteTiled(0, 0, 0, 0, 1, 1, 0, Tiles), Image, Error));
        TEST_EXPECT(!ReadBytes(Writer.WriteTiled(0, 0, 0, 0, 0, 1, 0, Tiles), Image, Error) && Error.Contains(TEXT("tiles")));

        FEXRWriter Subsampled;
        Subsampled.AddChannel("Y", EEXRPixelType::Half, 2, 2);
        TEST_EXPECT(!ReadBytes(Subsampled.WriteTiled(0, 0, 1, 1, 2, 2, 0, Tiles), Image, Error) && Error.Contains(TEXT("subsampled")));

        TArray<uint8> Truncated = Writer.Write(0, 0, 0, 0, 0, Lines);
        Truncated.Resize(Truncated.Size() - 1);
        TEST_EXPECT(!ReadBytes(Truncated, Image, Error) && !Error.IsEmpty());

        const uint8 Png[] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
        TEST_EXPECT(!OpenEXR::IsEXR(Png, sizeof(Png)) && !ReadBytes(TArray<uint8>(Png, sizeof(Png)), Image, Error) && Error.Contains(TEXT("isn't an OpenEXR file")));

        TArray<uint8> Valid = Writer.Write(0, 0, 0, 0, 0, Lines);
        TEST_EXPECT(OpenEXR::IsEXR(Valid.Data(), static_cast<uint64>(Valid.Size())));
    }

    TEST_SECTION(TEXT("Of several chunks that are damaged, decoded at once, the first in the file is the one named, whether it's its data or its header (3.27d)"));
    {
        // 256 lines of a half each, a chunk a line; a line of three bytes can't be one uncompressed
        FEXRWriter Writer;
        Writer.AddChannel("Y", EEXRPixelType::Half);
        const auto MakeLines = [](const TArray<int32>& Damaged)
        {
            TArray<TArray<uint8>> Lines;
            for (int32 Line = 0; Line < 256; ++Line)
            {
                FEXRWriter::AppendHalf(Lines.Emplace(), static_cast<float>(Line));
                if (Damaged.Contains(Line))
                {
                    Lines.Last().Add(0);
                }
            }

            return Lines;
        };

        FEXRImage       Image;
        FString         Error;
        TArray64<float> Values;
        TEST_EXPECT(ReadBytes(Writer.Write(0, 0, 0, 255, 0, MakeLines({})), Image, Error));
        OpenEXR::GetChannelFloats(Image, 0, Values);
        bool bInPlace = Values.Size() == 256;
        for (int32 Line = 0; bInPlace && Line < 256; ++Line)
        {
            bInPlace = Values[Line] == static_cast<float>(Line);
        }

        TEST_EXPECT(bInPlace);
        TEST_EXPECT(!ReadBytes(Writer.Write(0, 0, 0, 255, 0, MakeLines({ 90, 91, 200, 255 })), Image, Error) && Error.Contains(TEXT("lines 90 to 90")));

        // Chunk 150, 10 bytes as each after it, says it holds line 149, which the one before does
        TArray<uint8> Twice = Writer.Write(0, 0, 0, 255, 0, MakeLines({}));
        Twice[Twice.Size() - (256 - 150) * 10] = 149;
        TEST_EXPECT(!ReadBytes(Twice, Image, Error) && Error.Contains(TEXT("isn't valid")));

        TArray<uint8> Before = Writer.Write(0, 0, 0, 255, 0, MakeLines({ 40 }));
        Before[Before.Size() - (256 - 150) * 10] = 149;
        TEST_EXPECT(!ReadBytes(Before, Image, Error) && Error.Contains(TEXT("lines 40 to 40")));

        TArray<uint8> After = Writer.Write(0, 0, 0, 255, 0, MakeLines({ 200 }));
        After[After.Size() - (256 - 150) * 10 - 1] = 149;
        TEST_EXPECT(!ReadBytes(After, Image, Error) && Error.Contains(TEXT("isn't valid")));
    }

    TEST_SECTION(TEXT("A colour channel sampled every other pixel and line covers the pixels each sample spans (3.27d)"));
    {
        // Six by four, blue a sample for two pixels on every other line, each value its own
        FEXRWriter Writer;
        Writer.AddChannel("B", EEXRPixelType::Half, 2, 2);
        Writer.AddChannel("G", EEXRPixelType::Half);
        Writer.AddChannel("R", EEXRPixelType::Half);
        TArray<TArray<uint8>> Lines;
        for (int32 Y = 0; Y < 4; ++Y)
        {
            TArray<uint8>& Line = Lines.Emplace();
            for (int32 X = 0; Y % 2 == 0 && X < 3; ++X)
            {
                FEXRWriter::AppendHalf(Line, static_cast<float>(100 + Y * 10 + X));
            }

            for (int32 X = 0; X < 12; ++X)
            {
                FEXRWriter::AppendHalf(Line, static_cast<float>((X < 6 ? 200 : 300) + Y * 10 + X % 6));
            }
        }

        FEXRFile File;
        FString  Error;
        TEST_EXPECT(ReadBytes(Writer.Write(0, 0, 5, 3, 0, Lines), File.Parts.Emplace(), Error));
        const TArray<FEXRLayer> Layers = OpenEXR::FindLayers(File);
        TArray64<float>         Colors;
        bool                    bSpread = Layers.Size() == 1;
        if (bSpread)
        {
            OpenEXR::GetLayerColors(File, Layers[0], 0, Colors);
            bSpread = Colors.Size() == 6 * 4 * 4;
        }

        for (int32 Pixel = 0; bSpread && Pixel < 24; ++Pixel)
        {
            const int32 X = Pixel % 6;
            const int32 Y = Pixel / 6;
            bSpread = Colors[Pixel * 4] == 300.0f + Y * 10 + X && Colors[Pixel * 4 + 1] == 200.0f + Y * 10 + X && Colors[Pixel * 4 + 2] == 100.0f + (Y / 2) * 20 + X / 2 && Colors[Pixel * 4 + 3] == 1.0f;
        }

        TEST_EXPECT(bSpread);
    }

    TEST_SECTION(TEXT("A data or display window that's inverted, wraps or lies past OpenEXR's limit is refused, and one at the limit read"));
    {
        const auto ReadWindows = [](const TArray<int32>& Data, const TArray<int32>& Display, int32 XSampling, FString& OutError)
        {
            FEXRWriter Writer;
            Writer.AddChannel("Y", EEXRPixelType::Half, XSampling, 1);
            Writer.SetDisplayWindow(Display);
            TArray<TArray<uint8>> Lines;
            Lines.Emplace().Reset(XSampling == 1 ? 2 : 4098, uint8(0));

            FEXRImage Image;
            OutError.Clear();
            return ReadBytes(Writer.Write(Data[0], Data[1], Data[2], Data[3], 0, Lines), Image, OutError);
        };

        static constexpr int32 LARGEST = TNumericLimits<int32>::Max();
        static constexpr int32 LIMIT   = LARGEST / 2;

        FString Error;
        TEST_EXPECT(ReadWindows({ 0, LIMIT - 1, 0, LIMIT - 1 }, { 1 - LIMIT, 1 - LIMIT, LIMIT - 1, LIMIT - 1 }, 1, Error));
        TEST_EXPECT(!ReadWindows({ 0, LIMIT, 0, LIMIT }, {}, 1, Error) && Error.Contains(TEXT("data window")));
        TEST_EXPECT(!ReadWindows({ 0, LARGEST, 0, LARGEST }, {}, 1, Error) && Error.Contains(TEXT("data window")));
        TEST_EXPECT(!ReadWindows({ -1048576, 0, LARGEST, 0 }, {}, 1048576, Error) && Error.Contains(TEXT("data window")));
        TEST_EXPECT(!ReadWindows({ 0, 0, -1, 0 }, { 0, 0, 0, 0 }, 1, Error) && Error.Contains(TEXT("data window")));

        const TArray<int32> Displays[] =
        {
            { 0, 0, -2, 0 }, { 0, 0, -1, 0 }, { 0, 0, 0, -1 }, { LARGEST, 0, -LARGEST, 0 }, { -LIMIT, 0, 0, 0 }, { 0, -LIMIT, 0, 0 }, { 0, 0, LIMIT, 0 }, { 0, 0, 0, LIMIT },
        };

        for (const TArray<int32>& Display : Displays)
        {
            TEST_EXPECT(!ReadWindows({ 0, 0, 0, 0 }, Display, 1, Error) && Error.Contains(TEXT("display window")));
        }
    }

    TEST_SECTION(TEXT("An ordinary single-part file is stored as its tiled flag says, whatever type and chunk count its header names, and a deep one's type has to be OpenEXR's"));
    {
        FEXRImage Image;
        FString   Error;
        const auto HasValues = [&Image](const TArray<float>& Expected)
        {
            TArray64<float> Values;
            OpenEXR::GetChannelFloats(Image, 0, Values);
            bool bSame = Values.Size() == Expected.Size();
            for (int32 Index = 0; bSame && Index < Expected.Size(); ++Index)
            {
                bSame = Values[Index] == Expected[Index];
            }

            return bSame;
        };

        TArray<FEXRWriter::FTile> Tiles;
        for (int32 Tile = 0; Tile < 2; ++Tile)
        {
            Tiles.Emplace().TileX = Tile;
            FEXRWriter::AppendHalf(Tiles[Tile].Data, float(Tile + 1));
        }

        TArray<TArray<uint8>> Lines;
        FEXRWriter::AppendHalf(Lines.Emplace(), 3.0f);
        FEXRWriter::AppendHalf(Lines[0], 4.0f);

        for (const ANSICHAR* Type : { "scanlineimage", "tiledimage", "deeptile", "foo" })
        {
            FEXRWriter Writer;
            Writer.AddChannel("Y", EEXRPixelType::Half);
            Writer.AddAttribute("type", "string", MakeTextBytes(Type));
            Writer.AddAttribute("chunkCount", "int", { 99, 0, 0, 0 });
            TEST_EXPECT(ReadBytes(Writer.WriteTiled(0, 0, 1, 0, 1, 1, 0, Tiles), Image, Error) && Image.Header.Type == EEXRPartType::Tiled && HasValues({ 1.0f, 2.0f }));
            TEST_EXPECT(ReadBytes(Writer.Write(0, 0, 1, 0, 0, Lines), Image, Error) && Image.Header.Type == EEXRPartType::Scanline && HasValues({ 3.0f, 4.0f }));
        }

        FEXRWriter Deep;
        Deep.AddChannel("Y", EEXRPixelType::Half);
        Deep.AddAttribute("type", "string", MakeTextBytes("foo"));
        TEST_EXPECT(!ReadBytes(Deep.Write(0, 0, 1, 0, 0x800, Lines), Image, Error) && Error.Contains(TEXT("type")));

        // Every part of several needs a type OpenEXR defines
        TArray<uint8>       Parts;
        FEXRFile            File;
        const TArray<uint8> Known   = MakeTextBytes("scanlineimage");
        const TArray<uint8> Unknown = MakeTextBytes("scanlineimagX");
        TEST_EXPECT(ReadFixtureBytes(TEXT("multipart_views.exr"), Parts) && OpenEXR::Read(Parts.Data(), uint64(Parts.Size()), File, Error));
        for (int32 Index = 0; Index + Known.Size() <= Parts.Size(); ++Index)
        {
            if (Memory::Memcmp(&Parts[Index], Known.Data(), uint64(Known.Size())) == 0)
            {
                Memory::Memcpy(&Parts[Index], Unknown.Data(), uint64(Unknown.Size()));
                break;
            }
        }

        TEST_EXPECT(!OpenEXR::Read(Parts.Data(), uint64(Parts.Size()), File, Error) && Error.Contains(TEXT("lacks a type")));
    }

    TEST_SECTION(TEXT("A file without channels is refused, and so is a deep one of more pixels than it can count; uncompressed counts cut short are zeros"));
    {
        FEXRImage             Image;
        FString               Error;
        TArray<TArray<uint8>> Lines;
        Lines.Emplace();
        TEST_EXPECT(!ReadBytes(FEXRWriter().Write(0, 0, 0, 0, 0, Lines), Image, Error) && Error.Contains(TEXT("no channels")));

        FEXRWriter Deep;
        Deep.AddChannel("Z", EEXRPixelType::Float);
        TArray<TArray<uint8>> Tables;
        Tables.Add({ 0, 0, 0, 0 });
        TEST_EXPECT(!ReadBytes(Deep.WriteDeep(0, 0, 65535, 32767, 1, Tables, Lines, { 0 }), Image, Error) && Error.Contains(TEXT("deep data for")));

        TEST_EXPECT(ReadBytes(Deep.WriteDeep(0, 0, 999, 0, 1, Tables, Lines, { 0 }), Image, Error) && Image.Levels.Size() == 1 && Image.Levels[0].SampleCounts.Size() == 1000);
        for (int32 Index = 0; Image.Levels.Size() == 1 && Index < Image.Levels[0].SampleCounts.Size(); ++Index)
        {
            TEST_EXPECT(Image.Levels[0].SampleCounts[Index] == 0);
        }
    }

    TEST_SECTION(TEXT("Channels a header lists out of order hold their samples in the order of their names, and a name listed twice is refused"));
    {
        FEXRWriter Writer;
        for (const ANSICHAR* Name : { "R", "G", "B", "AA", "A" })
        {
            Writer.AddChannel(Name, EEXRPixelType::Half);
        }

        TArray<TArray<uint8>> Lines;
        TArray<uint8>&        Line = Lines.Emplace();
        for (const float Value : { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f })
        {
            FEXRWriter::AppendHalf(Line, Value);
        }

        FEXRImage     Image;
        FString       Error;
        const CHAR_T* Sorted[] = { TEXT("A"), TEXT("AA"), TEXT("B"), TEXT("G"), TEXT("R") };
        TEST_EXPECT(ReadBytes(Writer.Write(0, 0, 0, 0, 0, Lines), Image, Error) && Image.Header.Channels.Size() == 5);
        for (int32 Index = 0; Index < 5 && Image.Header.Channels.Size() == 5; ++Index)
        {
            TArray64<float> Values;
            OpenEXR::GetChannelFloats(Image, Index, Values);
            TEST_EXPECT(Image.Header.Channels[Index].Name.Equals(Sorted[Index]) && Values.Size() == 1 && Values[0] == float(Index + 1));
        }

        Writer.AddChannel("G", EEXRPixelType::Half);
        FEXRWriter::AppendHalf(Line, 6.0f);
        TEST_EXPECT(!ReadBytes(Writer.Write(0, 0, 0, 0, 0, Lines), Image, Error) && Error.Contains(TEXT("channels")));
    }

    TEST_SECTION(TEXT("A size the file's bytes can't unpack to is refused before there's memory made for it, and a run-length coded one at the limit read"));
    {
        FEXRImage Image;
        FString   Error;

        FEXRWriter Wide;
        for (int32 Channel = 0; Channel < 100; ++Channel)
        {
            Wide.AddChannel(StringCast<ANSICHAR>(*FString::Printf(TEXT("C%03d"), Channel)).Get(), EEXRPixelType::Half);
        }

        TArray<TArray<uint8>> Lines;
        Lines.Emplace();
        TEST_EXPECT(!ReadBytes(Wide.Write(0, 0, 65535, 0, 0, Lines), Image, Error) && Error.Contains(TEXT("more than its file")));
        TEST_EXPECT(!ReadBytes(Wide.Write(0, 0, 99999999, 0, 0, Lines), Image, Error) && Error.Contains(TEXT("2 GB")));

        // 65536 halves of zero: the first byte, and every other the same difference of none, in runs of 128
        FEXRWriter Runs;
        Runs.AddChannel("Y", EEXRPixelType::Half);
        Runs.SetCompression(EEXRCompression::RLE);
        TArray<uint8>& Line = Lines[0];
        Line.Append({ 0, 0 });
        for (int32 Run = 0; Run < 1023; ++Run)
        {
            Line.Append({ 127, 128 });
        }

        Line.Append({ 126, 128 });

        TArray64<float> Values;
        TEST_EXPECT(ReadBytes(Runs.Write(0, 0, 65535, 0, 0, Lines), Image, Error));
        OpenEXR::GetChannelFloats(Image, 0, Values);
        TEST_EXPECT(Values.Size() == 65536 && Values[0] == 0.0f && Values[65535] == 0.0f);
    }

    TEST_SECTION(TEXT("A DWA chunk that names more values than it stores, or more than its channels take, is refused, and so is one whose rules make integers lossy"));
    {
        const auto ReadChunk = [](const TArray<uint8>& Chunk, int32 Width, FEXRImage& OutImage, EEXRPixelType Type = EEXRPixelType::Half)
        {
            FEXRWriter Writer;
            Writer.AddChannel("R", Type);
            Writer.SetCompression(EEXRCompression::DWAA);
            TArray<TArray<uint8>> Lines;
            Lines.Add(Chunk);

            FString Error;
            return ReadBytes(Writer.Write(0, 0, Width - 1, 0, 0, Lines), OutImage, Error);
        };

        // One block whose AC values are an end alone and whose DC is 0; then 63 values the chunk doesn't store
        FEXRImage           Image;
        TArray64<float>     Values;
        const TArray<uint8> Dc = { 0, 0 };
        TEST_EXPECT(ReadChunk(MakeDWAChunk(1, MakeStoredZlib({ 0x00, 0xFF }), Dc), 64 / 8, Image));
        OpenEXR::GetChannelFloats(Image, 0, Values);
        TEST_EXPECT(Values.Size() == 8 && Values[0] == 0.0f && Values[7] == 0.0f);
        TEST_EXPECT(!ReadChunk(MakeDWAChunk(63, {}, Dc), 8, Image));
        TEST_EXPECT(!ReadChunk(MakeDWAChunk(64, MakeStoredZlib(TArray<uint8>(128)), Dc), 8, Image));

        // A line of 34603008 blocks, whose AC count is past 2^31, in a file padded to what such a line could unpack from
        TArray<uint8> Padded = MakeDWAChunk(2147483648ull, MakeStoredZlib({ 0x00, 0xFF }), Dc);
        Padded.Resize(8192);
        TEST_EXPECT(!ReadChunk(Padded, 276824064, Image));

        // A rule of the chunk's own: the name's end, the lossy scheme outside a triplet, and the type
        for (const EEXRPixelType Type : { EEXRPixelType::UInt, EEXRPixelType::Half, EEXRPixelType::Float })
        {
            const TArray<uint8> Chunk = MakeDWAChunk(1, MakeStoredZlib({ 0x00, 0xFF }), Dc, { 'R', 0, 1 << 2, static_cast<uint8>(Type) });
            TEST_EXPECT(ReadChunk(Chunk, 8, Image, Type) == (Type != EEXRPixelType::UInt));
        }
    }

    TEST_SECTION(TEXT("An HTJ2K codestream of another size than its chunk, or whose tiles start away from its image, is refused"));
    {
        TArray<uint8> Bytes;
        TEST_EXPECT(ReadFixtureBytes(TEXT("bw_half_htj2k.exr"), Bytes));

        // The first codestream's SIZ, whose sizes and offsets follow its length and capabilities
        int32 Start = -1;
        for (int32 Index = 0; Index + 48 < Bytes.Size() && Start < 0; ++Index)
        {
            Start = Bytes[Index] == 0xFF && Bytes[Index + 1] == 0x4F && Bytes[Index + 2] == 0xFF && Bytes[Index + 3] == 0x51 ? Index + 8 : -1;
        }

        TEST_EXPECT(Start > 0);
        const auto ReadPatched = [&Bytes, Start](const TArray<uint32>& Sizes)
        {
            TArray<uint8> Patched = Bytes;
            for (int32 Index = 0; Start > 0 && Index < Sizes.Size() * 4; ++Index)
            {
                Patched[Start + Index] = static_cast<uint8>(Sizes[Index / 4] >> (24 - 8 * (Index % 4)));
            }

            FEXRImage Image;
            FString   Error;
            return ReadBytes(Patched, Image, Error);
        };

        // Width, height, image offset, tile size and tile offset
        TArray<uint32> Sizes;
        for (int32 Field = 0; Start > 0 && Field < 8; ++Field)
        {
            const uint8* At = Bytes.Data() + Start + Field * 4;
            Sizes.Add((uint32(At[0]) << 24) | (uint32(At[1]) << 16) | (uint32(At[2]) << 8) | uint32(At[3]));
        }

        TEST_EXPECT(Sizes.Size() == 8 && ReadPatched(Sizes));
        if (Sizes.Size() == 8)
        {
            const uint32 Width  = Sizes[0];
            const uint32 Height = Sizes[1];
            TEST_EXPECT(!ReadPatched({ 0xFFFFFFFFu, 1 }));
            TEST_EXPECT(!ReadPatched({ 46340, 46340 }));
            TEST_EXPECT(!ReadPatched({ 0x80000000u + Width, Height, 0x80000000u, 0, 0x80000000u + Width, Height, 0, 0 }));
            TEST_EXPECT(!ReadPatched({ 100 + Width, Height, 100, 0, 10, Height, 0, 0 }));
            TEST_EXPECT(!ReadPatched({ Width, 100 + Height, 0, 100, Width, 10, 0, 0 }));
            TEST_EXPECT(!ReadPatched({ Width, Height, 0, 0, Width, Height, 1, 0 }));
            TEST_EXPECT(!ReadPatched({ Width, Height, 0, 0, Width, Height, 0, 1 }));

            // What refuses each: the codestream alone, from its SOC on, against the limits its chunk gives
            const TArray<uint8> Codestream(Bytes.Data() + Start - 8, Bytes.Size() - Start + 8);
            FHTJ2KLimits        Limits;
            Limits.NumComponents = (int32(Codestream[40]) << 8) | Codestream[41];
            Limits.MaxWidth      = Width;
            Limits.MaxHeight     = Height;

            FHTJ2KImage Image;
            FString     Error;
            const auto  Decode = [&Image, &Error](const TArray<uint8>& Stream, const FHTJ2KLimits& Given)
            {
                Error.Clear();
                return HTJ2K::Decode(Stream.Data(), uint64(Stream.Size()), Given, Image, Error);
            };

            TEST_EXPECT(Decode(Codestream, Limits) && Image.Width == int32(Width) && Image.Height == int32(Height) && Image.Components.Size() == Limits.NumComponents);
            for (int32 Limit = 0; Limit < 4; ++Limit)
            {
                FHTJ2KLimits Other = Limits;
                Other.NumComponents += Limit == 0 ? 1 : (Limit == 1 ? -1 : 0);
                Other.MaxWidth      -= Limit == 2 ? 1 : 0;
                Other.MaxHeight     -= Limit == 3 ? 1 : 0;
                TEST_EXPECT(!Decode(Codestream, Other) && Error.Contains(TEXT("components of")));
            }

            // Each of the tiles' sizes and offsets that leaves the image area's first sample out of the first tile
            for (const TArray<uint32>& Tiles : { TArray<uint32>{ 100, 0, 10, Height, 0, 0 }, TArray<uint32>{ 0, 100, Width, 10, 0, 0 }, TArray<uint32>{ 0, 0, Width, Height, 1, 0 }, TArray<uint32>{ 0, 0, Width, Height, 0, 1 } })
            {
                TArray<uint32> Fields = { Width + Tiles[0], Height + Tiles[1] };
                Fields.Append(Tiles);

                TArray<uint8> Patched = Codestream;
                for (int32 Index = 0; Index < Fields.Size() * 4; ++Index)
                {
                    Patched[8 + Index] = static_cast<uint8>(Fields[Index / 4] >> (24 - 8 * (Index % 4)));
                }

                TEST_EXPECT(!Decode(Patched, Limits) && Error.Contains(TEXT("tiles don't start")));
            }

            // A table nonlinearity of two points for the first component, after the SIZ: 16 bits, from a smallest to a largest input
            const int32 SizEnd = 4 + ((int32(Codestream[4]) << 8) | Codestream[5]);
            for (const uint32 Max : { 0xFFFFFFFFu, 0xFFFFFFFEu })
            {
                TArray<uint8> Curve = { 0xFF, 0x76, 0, 21, 0, 0, 15, 2, 0, 1 };
                for (const uint32 Value : { Max == 0xFFFFFFFFu ? 0u : 0xFFFFFFFDu, Max })
                {
                    Curve.Append({ static_cast<uint8>(Value >> 24), static_cast<uint8>(Value >> 16), static_cast<uint8>(Value >> 8), static_cast<uint8>(Value) });
                }

                Curve.Append({ 16, 0, 0, 0xFF, 0xFF });
                TArray<uint8> Curved(Codestream.Data(), SizEnd);
                Curved.Append(Curve);
                Curved.Append(TArray<uint8>(Codestream.Data() + SizEnd, Codestream.Size() - SizEnd));

                // The second range's two ends are the same float, so there's nothing between them
                const bool bDecoded = Decode(Curved, Limits);
                TEST_EXPECT(Max == 0xFFFFFFFFu ? bDecoded : (!bDecoded && Error.Contains(TEXT("NLT marker"))));
            }
        }
    }

    TEST_SECTION(TEXT("Primaries that don't make a colour space convert nothing, and luminance takes Rec. 709's weights for them"));
    {
        FEXRWriter Writer;
        for (const ANSICHAR* Name : { "BY", "RY", "Y" })
        {
            Writer.AddChannel(Name, EEXRPixelType::Half);
        }

        TArray<TArray<uint8>> Lines;
        TArray<uint8>&        Line = Lines.Emplace();
        for (const float Value : { 0.5f, -0.25f, 0.5f })
        {
            FEXRWriter::AppendHalf(Line, Value);
        }

        TArray64<float> Colors[2];
        for (int32 Pass = 0; Pass < 2; ++Pass)
        {
            FEXRFile File;
            FString  Error;
            FMatrix3 Matrix;
            TEST_EXPECT(ReadBytes(Writer.Write(0, 0, 0, 0, 0, Lines), File.Parts.Emplace(), Error));
            TEST_EXPECT(OpenEXR::GetRec709Matrix(File.Parts[0].Header, Matrix) == (Pass == 0) && Matrix == FMatrix3::Identity());

            const TArray<FEXRLayer> Layers = OpenEXR::FindLayers(File);
            TEST_EXPECT(Layers.Size() == 1);
            if (Layers.Size() == 1)
            {
                OpenEXR::GetLayerColors(File, Layers[0], 0, Colors[Pass]);
            }

            Writer.AddAttribute("chromaticities", "chromaticities", TArray<uint8>(32));
        }

        TEST_EXPECT(Colors[0].Size() == 4 && Colors[1].Size() == 4 && Memory::Memcmp(Colors[0].Data(), Colors[1].Data(), 4 * sizeof(float)) == 0 && Colors[0][0] == 0.375f && Colors[0][2] == 0.75f);
    }

    TEST_END();
}
