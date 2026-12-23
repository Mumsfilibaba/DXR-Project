#include "Core/Compression/Inflate.h"
#include "Core/Image/ImageMemory.h"
#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/BinaryReader.h"
#include "Core/Misc/FrameProfiler.h"
#include "Core/Platform/CriticalSection.h"
#include "Core/Tasks/ParallelFor.h"
#include "Core/Templates/NumericLimits.h"
#include "Core/Threading/ScopedLock.h"
#include "FormatOpenEXR/OpenEXR.h"
#include "FormatOpenEXR/OpenEXRCodecs.h"

// 20000630, the bytes 76 2F 31 01
static constexpr uint32 EXR_MAGIC   = 20000630;
static constexpr uint32 EXR_VERSION = 2;

// The flags above the version number
static constexpr uint32 EXR_TILED_FLAG     = 0x200;
static constexpr uint32 EXR_NON_IMAGE_FLAG = 0x800;
static constexpr uint32 EXR_MULTIPART_FLAG = 0x1000;
static constexpr uint32 EXR_KNOWN_FLAGS    = 0x200 | 0x400 | 0x800 | 0x1000;

// A chunk of lines starts with its first line's y and its data's size; a tile with its column and row among its level's tiles, its level's
// numbers across and down, and its data's size
static constexpr uint64 LINE_CHUNK_HEADER_SIZE = 8;
static constexpr uint64 TILE_CHUNK_HEADER_SIZE = 20;

// A deep chunk has, instead of its data's size, the packed sizes of its sample count table and of its samples, and the samples' unpacked
// size
static constexpr uint64 DEEP_SIZES_SIZE = 3 * sizeof(uint64);

// OpenEXR's limit on a tile's width and height
static constexpr uint32 MAX_TILE_SIZE = 0x7FFFFFFF / 4;

// OpenEXR's limit on a window's corners either side of 0, which keeps a window's size within 32 bits
static constexpr int32 MAX_WINDOW_CORNER = 0x7FFFFFFF / 2;

// Where a tiled level's tiles start among the image's chunks, and how many it has across and down
struct FEXRLevelTiles
{
    int64 FirstChunk = 0;
    int64 NumTilesX  = 0;
    int64 NumTilesY  = 0;
};

// What a header says about how its part is stored, beyond FEXRHeader: the chunk count multi-part files give, and whether a type OpenEXR
// defines is named
struct FEXRHeaderStorage
{
    int64 ChunkCount = -1;
    bool  bType      = false;
};

// The part of a level one chunk holds, in pixels from the level's corner, and its place among the image's chunks
struct FEXRChunkRegion
{
    int32 LevelIndex = 0;
    int64 ChunkIndex = 0;
    int32 MinX       = 0;
    int32 MaxX       = -1;
    int32 MinY       = 0;
    int32 MaxY       = -1;
};

static int32 GetLinesPerChunk(EEXRCompression Compression)
{
    switch (Compression)
    {
        case EEXRCompression::ZIP:
        case EEXRCompression::PXR24:    return 16;
        case EEXRCompression::PIZ:
        case EEXRCompression::B44:
        case EEXRCompression::B44A:
        case EEXRCompression::DWAA:
        case EEXRCompression::HTJ2K32:  return 32;
        case EEXRCompression::DWAB:
        case EEXRCompression::HTJ2K256:
        case EEXRCompression::LJ2K:     return 256;
        default:                        return 1;
    }
}

// The most bytes a byte of a compression's data can unpack to, or 0 for one that has no such bound: RLE's run of 128 from 2 bytes, DEFLATE's
// 1032, a third more for PXR24's floats of 3 bytes, PIZ's 255 values of 2 bytes from 9 bits, B44A's 32 bytes from a flat block's 3, DWA's 64
// floats from a deflated value of 2 bytes, and Zstandard's block of 128 KB from 4 bytes
static int64 GetLargestRatio(EEXRCompression Compression)
{
    switch (Compression)
    {
        case EEXRCompression::None:  return 1;
        case EEXRCompression::RLE:   return 64;
        case EEXRCompression::ZIPS:
        case EEXRCompression::ZIP:   return 1032;
        case EEXRCompression::PXR24: return 1376;
        case EEXRCompression::PIZ:   return 512;
        case EEXRCompression::B44:
        case EEXRCompression::B44A:  return 11;
        case EEXRCompression::DWAA:
        case EEXRCompression::DWAB:  return 132096;
        case EEXRCompression::ZSTD:  return 32768;
        default:                     return 0;
    }
}

static bool IsDeep(EEXRPartType Type)
{
    return Type == EEXRPartType::DeepScanline || Type == EEXRPartType::DeepTiled;
}

// The size of a chunk's header after its part number: its lines' or tile's place, then its data's size or a deep chunk's three
static uint64 GetChunkHeaderSize(EEXRPartType Type)
{
    const bool   bTiled = Type == EEXRPartType::Tiled || Type == EEXRPartType::DeepTiled;
    const uint64 Place  = (bTiled ? TILE_CHUNK_HEADER_SIZE : LINE_CHUNK_HEADER_SIZE) - sizeof(int32);
    return Place + (IsDeep(Type) ? DEEP_SIZES_SIZE : sizeof(int32));
}

static bool ReadBox(const FEXRAttribute& Attribute, FEXRBox& OutBox)
{
    FBinaryReader Reader(Attribute.Value.Data(), static_cast<uint64>(Attribute.Value.Size()));
    OutBox.MinX = Reader.ReadInt32();
    OutBox.MinY = Reader.ReadInt32();
    OutBox.MaxX = Reader.ReadInt32();
    OutBox.MaxY = Reader.ReadInt32();
    return !Reader.HasError() && Attribute.Type.Equals(TEXT("box2i"));
}

// Whether a window holds a pixel and its corners are within OpenEXR's limit
static bool IsValidWindow(const FEXRBox& Window)
{
    return Window.MinX <= Window.MaxX && Window.MinY <= Window.MaxY && Window.MinX > -MAX_WINDOW_CORNER && Window.MinY > -MAX_WINDOW_CORNER &&
        Window.MaxX < MAX_WINDOW_CORNER && Window.MaxY < MAX_WINDOW_CORNER;
}

static bool ReadChannelList(const FEXRAttribute& Attribute, TArray<FEXRChannel>& OutChannels)
{
    FBinaryReader Reader(Attribute.Value.Data(), static_cast<uint64>(Attribute.Value.Size()));
    while (!Reader.HasError() && Reader.GetRemaining() > 1)
    {
        FEXRChannel& Channel = OutChannels.Emplace();
        Channel.Name = Reader.ReadNullTerminatedString();

        const int32 Type = Reader.ReadInt32();
        Channel.bLinear   = Reader.ReadUInt8() != 0;
        Reader.Skip(3);
        Channel.XSampling = Reader.ReadInt32();
        Channel.YSampling = Reader.ReadInt32();

        if (Type < 0 || Type > int32(EEXRPixelType::Float))
        {
            return false;
        }

        Channel.Type = static_cast<EEXRPixelType>(Type);
    }

    if (Reader.HasError() || Reader.ReadUInt8() != 0 || !Attribute.Type.Equals(TEXT("chlist")))
    {
        return false;
    }

    // OpenEXR keeps channels sorted by name, and lays out their samples that way, whatever order the list is in
    OutChannels.SortWithPredicate([](const FEXRChannel& Left, const FEXRChannel& Right)
    {
        return Left.Name < Right.Name;
    });

    for (int32 Index = 1; Index < OutChannels.Size(); ++Index)
    {
        if (OutChannels[Index].Name.Equals(OutChannels[Index - 1].Name))
        {
            return false;
        }
    }

    return true;
}

static bool ReadTileDesc(const FEXRAttribute& Attribute, FEXRTileDesc& OutTiles)
{
    FBinaryReader Reader(Attribute.Value.Data(), static_cast<uint64>(Attribute.Value.Size()));
    const uint32 Width     = Reader.ReadUInt32();
    const uint32 Height    = Reader.ReadUInt32();
    const uint8  Mode      = Reader.ReadUInt8();
    const uint8  LevelMode = Mode & 0x0F;
    const uint8  Rounding  = Mode >> 4;

    if (Reader.HasError() || !Attribute.Type.Equals(TEXT("tiledesc")) || Width == 0 || Height == 0 || Width > MAX_TILE_SIZE || Height > MAX_TILE_SIZE ||
        LevelMode > uint8(EEXRLevelMode::Ripmap) || Rounding > uint8(EEXRLevelRounding::Up))
    {
        return false;
    }

    OutTiles.Width     = static_cast<int32>(Width);
    OutTiles.Height    = static_cast<int32>(Height);
    OutTiles.LevelMode = static_cast<EEXRLevelMode>(LevelMode);
    OutTiles.Rounding  = static_cast<EEXRLevelRounding>(Rounding);
    return true;
}

// A string attribute is its bytes, with no length or terminator of its own
static FString ReadStringValue(const FEXRAttribute& Attribute)
{
    FBinaryReader Reader(Attribute.Value.Data(), static_cast<uint64>(Attribute.Value.Size()));
    return Reader.ReadString(Reader.GetRemaining());
}

static bool ReadStringVector(const FEXRAttribute& Attribute, TArray<FString>& OutStrings)
{
    FBinaryReader Reader(Attribute.Value.Data(), static_cast<uint64>(Attribute.Value.Size()));
    while (!Reader.HasError() && Reader.GetRemaining() > 0)
    {
        const int32 Length = Reader.ReadInt32();
        OutStrings.Add(Length >= 0 ? Reader.ReadString(static_cast<uint64>(Length)) : FString());
        if (Length < 0)
        {
            return false;
        }
    }

    return !Reader.HasError() && Attribute.Type.Equals(TEXT("stringvector"));
}

static bool ReadChromaticities(const FEXRAttribute& Attribute, FChromaticities& OutChromaticities)
{
    FBinaryReader Reader(Attribute.Value.Data(), static_cast<uint64>(Attribute.Value.Size()));
    for (FChromaticity* Point : { &OutChromaticities.Red, &OutChromaticities.Green, &OutChromaticities.Blue, &OutChromaticities.White })
    {
        Point->X = Reader.ReadFloat();
        Point->Y = Reader.ReadFloat();
    }

    return !Reader.HasError() && Attribute.Type.Equals(TEXT("chromaticities"));
}

static bool ReadChromaticity(const FEXRAttribute& Attribute, FChromaticity& OutPoint)
{
    FBinaryReader Reader(Attribute.Value.Data(), static_cast<uint64>(Attribute.Value.Size()));
    OutPoint.X = Reader.ReadFloat();
    OutPoint.Y = Reader.ReadFloat();
    return !Reader.HasError() && Attribute.Type.Equals(TEXT("v2f"));
}

static bool ReadPartType(const FEXRAttribute& Attribute, EEXRPartType& OutType)
{
    const FString Type  = ReadStringValue(Attribute);
    const CHAR_T* Names[] = { TEXT("scanlineimage"), TEXT("tiledimage"), TEXT("deepscanline"), TEXT("deeptile") };
    for (int32 Index = 0; Index < 4; ++Index)
    {
        if (Type.Equals(Names[Index]))
        {
            OutType = static_cast<EEXRPartType>(Index);
            return Attribute.Type.Equals(TEXT("string"));
        }
    }

    return false;
}

static bool ReadHeader(FBinaryReader& Reader, FEXRHeader& OutHeader, FEXRHeaderStorage& OutStorage, FString& OutError)
{
    bool bChannels      = false;
    bool bCompression   = false;
    bool bDataWindow    = false;
    bool bDisplayWindow = false;
    bool bLineOrder     = false;

    while (!Reader.HasError())
    {
        if (Reader.GetRemaining() > 0 && Reader.GetData()[Reader.Tell()] == 0)
        {
            Reader.Skip(1);
            break;
        }

        FEXRAttribute& Attribute = OutHeader.Attributes.Emplace();
        Attribute.Name = Reader.ReadNullTerminatedString();
        Attribute.Type = Reader.ReadNullTerminatedString();

        const int32  ValueSize = Reader.ReadInt32();
        const uint8* Value     = ValueSize >= 0 ? Reader.ReadView(static_cast<uint64>(ValueSize)) : nullptr;
        if (!Value)
        {
            OutError = FString(TEXT("its header ends early"));
            return false;
        }

        Attribute.Value.Append(Value, ValueSize);

        bool bValid = true;
        if (Attribute.Name.Equals(TEXT("channels")))
        {
            bValid    = ReadChannelList(Attribute, OutHeader.Channels);
            bChannels = true;
        }
        else if (Attribute.Name.Equals(TEXT("compression")))
        {
            bValid       = ValueSize == 1;
            bCompression = bValid;
            OutHeader.Compression = static_cast<EEXRCompression>(bValid ? Value[0] : 0);
        }
        else if (Attribute.Name.Equals(TEXT("dataWindow")))
        {
            bValid      = ReadBox(Attribute, OutHeader.DataWindow);
            bDataWindow = bValid;
        }
        else if (Attribute.Name.Equals(TEXT("displayWindow")))
        {
            bValid         = ReadBox(Attribute, OutHeader.DisplayWindow);
            bDisplayWindow = bValid;
        }
        else if (Attribute.Name.Equals(TEXT("lineOrder")))
        {
            bValid     = ValueSize == 1 && Value[0] <= uint8(EEXRLineOrder::RandomY);
            bLineOrder = bValid;
            OutHeader.LineOrder = static_cast<EEXRLineOrder>(bValid ? Value[0] : 0);
        }
        else if (Attribute.Name.Equals(TEXT("pixelAspectRatio")) && ValueSize == 4)
        {
            Memory::Memcpy(&OutHeader.PixelAspectRatio, Value, sizeof(float));
        }
        else if (Attribute.Name.Equals(TEXT("tiles")))
        {
            bValid = ReadTileDesc(Attribute, OutHeader.Tiles.Emplace());
        }
        else if (Attribute.Name.Equals(TEXT("name")))
        {
            bValid         = Attribute.Type.Equals(TEXT("string"));
            OutHeader.Name = ReadStringValue(Attribute);
        }
        else if (Attribute.Name.Equals(TEXT("view")))
        {
            bValid         = Attribute.Type.Equals(TEXT("string"));
            OutHeader.View = ReadStringValue(Attribute);
        }
        else if (Attribute.Name.Equals(TEXT("type")))
        {
            OutStorage.bType = ReadPartType(Attribute, OutHeader.Type);
        }
        else if (Attribute.Name.Equals(TEXT("chunkCount")))
        {
            FBinaryReader CountReader(Value, static_cast<uint64>(ValueSize));
            OutStorage.ChunkCount = CountReader.ReadInt32();
            bValid                = !CountReader.HasError() && OutStorage.ChunkCount >= 0 && Attribute.Type.Equals(TEXT("int"));
        }
        else if (Attribute.Name.Equals(TEXT("multiView")))
        {
            bValid = ReadStringVector(Attribute, OutHeader.Views);
        }
        else if (Attribute.Name.Equals(TEXT("chromaticities")))
        {
            bValid = ReadChromaticities(Attribute, OutHeader.Chromaticities.Emplace());
        }
        else if (Attribute.Name.Equals(TEXT("adoptedNeutral")))
        {
            bValid = ReadChromaticity(Attribute, OutHeader.AdoptedNeutral.Emplace());
        }
        else if (Attribute.Name.Equals(TEXT("envmap")))
        {
            bValid = ValueSize == 1 && Value[0] <= uint8(EEXREnvMap::Cube) && Attribute.Type.Equals(TEXT("envmap"));
            OutHeader.EnvMap.Emplace(static_cast<EEXREnvMap>(bValid ? Value[0] : 0));
        }

        if (!bValid)
        {
            OutError = FString::Printf(TEXT("its %s attribute isn't valid"), *Attribute.Name);
            return false;
        }
    }

    if (Reader.HasError())
    {
        OutError = FString(TEXT("its header ends early"));
        return false;
    }

    if (!bChannels || !bCompression || !bDataWindow || !bDisplayWindow || !bLineOrder)
    {
        OutError = FString(TEXT("its header lacks one of channels, compression, dataWindow, displayWindow and lineOrder"));
        return false;
    }

    return true;
}

int32 EXRCodecs::GetPixelSize(EEXRPixelType Type)
{
    return Type == EEXRPixelType::Half ? 2 : 4;
}

bool EXRCodecs::DecodeRLE(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize)
{
    uint64 In  = 0;
    uint64 Out = 0;
    while (In < InputSize)
    {
        const int32 Count = static_cast<int8>(Input[In++]);
        if (Count < 0)
        {
            const uint64 Literals = static_cast<uint64>(-Count);
            if (Literals > InputSize - In || Literals > OutputSize - Out)
            {
                return false;
            }

            Memory::Memcpy(Output + Out, Input + In, Literals);
            In  += Literals;
            Out += Literals;
        }
        else
        {
            const uint64 Run = static_cast<uint64>(Count) + 1;
            if (In >= InputSize || Run > OutputSize - Out)
            {
                return false;
            }

            Memory::Memset(Output + Out, Input[In++], Run);
            Out += Run;
        }
    }

    return Out == OutputSize;
}

void EXRCodecs::UndoPredictorAndSplit(uint8* Bytes, uint64 Size, uint8* Output)
{
    for (uint64 Index = 1; Index < Size; ++Index)
    {
        Bytes[Index] = static_cast<uint8>(Bytes[Index - 1] + Bytes[Index] - 128);
    }

    const uint8* First  = Bytes;
    const uint8* Second = Bytes + (Size + 1) / 2;
    for (uint64 Index = 0; Index < Size; ++Index)
    {
        Output[Index] = (Index % 2 == 0) ? *First++ : *Second++;
    }
}

static bool DecompressChunk(EEXRCompression Compression, const FEXRChunkLines& Lines, const uint8* Packed, uint64 PackedSize, uint8* Output, uint64 OutputSize, TArray<uint8>& Scratch)
{
    switch (Compression)
    {
        case EEXRCompression::RLE:
            if (!Scratch.TryResizeUninitialized(static_cast<int32>(OutputSize)) || !EXRCodecs::DecodeRLE(Packed, PackedSize, Scratch.Data(), OutputSize))
            {
                return false;
            }

            EXRCodecs::UndoPredictorAndSplit(Scratch.Data(), OutputSize, Output);
            return true;

        case EEXRCompression::ZIPS:
        case EEXRCompression::ZIP:
            if (!Scratch.TryResizeUninitialized(static_cast<int32>(OutputSize)) || !Inflate::DecompressZlib(Packed, PackedSize, Scratch.Data(), OutputSize))
            {
                return false;
            }

            EXRCodecs::UndoPredictorAndSplit(Scratch.Data(), OutputSize, Output);
            return true;

        case EEXRCompression::PIZ:
            return EXRCodecs::DecompressPIZ(Lines, Packed, PackedSize, Output, OutputSize);

        case EEXRCompression::PXR24:
            return EXRCodecs::DecompressPXR24(Lines, Packed, PackedSize, Output, OutputSize);

        case EEXRCompression::B44:
        case EEXRCompression::B44A:
            return EXRCodecs::DecompressB44(Lines, Packed, PackedSize, Output, OutputSize);

        case EEXRCompression::ZSTD:
            return EXRCodecs::DecompressZSTD(Lines, Packed, PackedSize, Output, OutputSize);

        case EEXRCompression::HTJ2K256:
        case EEXRCompression::HTJ2K32:
        case EEXRCompression::LJ2K:
            return EXRCodecs::DecompressHTJ2K(Lines, Compression == EEXRCompression::LJ2K, Packed, PackedSize, Output, OutputSize);

        case EEXRCompression::DWAA:
        case EEXRCompression::DWAB:
            return EXRCodecs::DecompressDWA(Lines, Packed, PackedSize, Output, OutputSize);

        default:
            return false;
    }
}

// Rebuilds damaged offset tables by walking the chunks from the end of the tables, each one's header giving where the next starts and, in a
// multi-part file, whose part it is
static bool RebuildOffsets(const uint8* Data, uint64 Size, uint64 TablesEnd, const FEXRFile& File, bool bMultipart, TArray<TArray<uint64>>& InOutOffsets)
{
    TArray<int32> NumFound;
    NumFound.Reset(InOutOffsets.Size(), 0);

    int64 NumChunks = 0;
    for (const TArray<uint64>& Offsets : InOutOffsets)
    {
        NumChunks += Offsets.Size();
    }

    FBinaryReader Reader(Data, Size);
    uint64 Offset = TablesEnd;
    for (int64 Chunk = 0; Chunk < NumChunks; ++Chunk)
    {
        if (!Reader.Seek(Offset))
        {
            return false;
        }

        const int32 PartIndex = bMultipart ? Reader.ReadInt32() : 0;
        if (Reader.HasError() || PartIndex < 0 || PartIndex >= InOutOffsets.Size() || NumFound[PartIndex] >= InOutOffsets[PartIndex].Size())
        {
            return false;
        }

        const EEXRPartType Type       = File.Parts[PartIndex].Header.Type;
        const uint64       HeaderSize = GetChunkHeaderSize(Type) + (bMultipart ? sizeof(int32) : 0);
        const uint64       SizesSize  = IsDeep(Type) ? DEEP_SIZES_SIZE : sizeof(int32);
        if (!Reader.Seek(Offset + HeaderSize - SizesSize))
        {
            return false;
        }

        // A deep chunk holds its packed table and its packed samples, its unpacked size aside
        uint64 PackedSize = 0;
        if (IsDeep(Type))
        {
            PackedSize  = Reader.ReadUInt64();
            PackedSize += Reader.ReadUInt64();
        }
        else
        {
            const int32 FlatSize = Reader.ReadInt32();
            PackedSize = FlatSize >= 0 ? static_cast<uint64>(FlatSize) : ~0ull;
        }

        if (Reader.HasError() || PackedSize > Size - Offset - HeaderSize)
        {
            return false;
        }

        InOutOffsets[PartIndex][NumFound[PartIndex]++] = Offset;
        Offset += HeaderSize + PackedSize;
    }

    return true;
}

// floor(log2(Value)), or ceil(log2(Value)) when rounding up
static int32 RoundLog2(int64 Value, EEXRLevelRounding Rounding)
{
    int32 Log        = 0;
    bool  bRemainder = false;
    while (Value > 1)
    {
        bRemainder = bRemainder || (Value & 1) != 0;
        Value    >>= 1;
        ++Log;
    }

    return Log + (Rounding == EEXRLevelRounding::Up && bRemainder ? 1 : 0);
}

static int32 GetLevelSize(int64 Size, int32 Level, EEXRLevelRounding Rounding)
{
    const int64 Divisor   = int64(1) << Level;
    int64       LevelSize = Size / Divisor;
    if (Rounding == EEXRLevelRounding::Up && LevelSize * Divisor < Size)
    {
        ++LevelSize;
    }

    return static_cast<int32>(Math::Max<int64>(LevelSize, 1));
}

// Adds the levels a tiled image stores in the file's order, a ripmap's row by row, with where each one's tiles start among the chunks
static void AddTiledLevels(FEXRImage& Image, int64 Width, int64 Height, TArray<FEXRLevelTiles>& OutLevelTiles, int64& OutNumChunks)
{
    const FEXRTileDesc& Tiles = Image.Header.Tiles.GetValue();

    int32 NumLevelsX = 1;
    int32 NumLevelsY = 1;
    if (Tiles.LevelMode == EEXRLevelMode::Mipmap)
    {
        NumLevelsX = RoundLog2(Math::Max(Width, Height), Tiles.Rounding) + 1;
        NumLevelsY = NumLevelsX;
    }
    else if (Tiles.LevelMode == EEXRLevelMode::Ripmap)
    {
        NumLevelsX = RoundLog2(Width, Tiles.Rounding) + 1;
        NumLevelsY = RoundLog2(Height, Tiles.Rounding) + 1;
    }

    OutNumChunks = 0;
    for (int32 LevelY = 0; LevelY < NumLevelsY; ++LevelY)
    {
        for (int32 LevelX = 0; LevelX < NumLevelsX; ++LevelX)
        {
            if (Tiles.LevelMode != EEXRLevelMode::Ripmap && LevelX != LevelY)
            {
                continue;
            }

            FEXRLevel& Level = Image.Levels.Emplace();
            Level.LevelX = LevelX;
            Level.LevelY = LevelY;
            Level.Width  = GetLevelSize(Width, LevelX, Tiles.Rounding);
            Level.Height = GetLevelSize(Height, LevelY, Tiles.Rounding);

            FEXRLevelTiles& LevelTiles = OutLevelTiles.Emplace();
            LevelTiles.FirstChunk = OutNumChunks;
            LevelTiles.NumTilesX  = (int64(Level.Width) + Tiles.Width - 1) / Tiles.Width;
            LevelTiles.NumTilesY  = (int64(Level.Height) + Tiles.Height - 1) / Tiles.Height;
            OutNumChunks         += LevelTiles.NumTilesX * LevelTiles.NumTilesY;
        }
    }
}

// A tile's header: its column and row among its level's tiles and its level's numbers across and down, checked against the levels stored
static bool ReadTileRegion(FBinaryReader& Reader, const FEXRImage& Image, const TArray<FEXRLevelTiles>& LevelTiles, FEXRChunkRegion& OutRegion)
{
    const int32 TileX  = Reader.ReadInt32();
    const int32 TileY  = Reader.ReadInt32();
    const int32 LevelX = Reader.ReadInt32();
    const int32 LevelY = Reader.ReadInt32();

    const FEXRTileDesc& Tiles      = Image.Header.Tiles.GetValue();
    const int32         NumLevelsX = Image.Levels.Last().LevelX + 1;
    const int64         LevelIndex = Tiles.LevelMode == EEXRLevelMode::Ripmap ? int64(LevelY) * NumLevelsX + LevelX : int64(LevelX);
    if (Reader.HasError() || LevelX < 0 || LevelY < 0 || LevelX >= NumLevelsX || LevelIndex >= Image.Levels.Size())
    {
        return false;
    }

    const FEXRLevel&      Level = Image.Levels[static_cast<int32>(LevelIndex)];
    const FEXRLevelTiles& Grid  = LevelTiles[static_cast<int32>(LevelIndex)];
    if (Level.LevelX != LevelX || Level.LevelY != LevelY || TileX < 0 || TileY < 0 || TileX >= Grid.NumTilesX || TileY >= Grid.NumTilesY)
    {
        return false;
    }

    OutRegion.LevelIndex = static_cast<int32>(LevelIndex);
    OutRegion.ChunkIndex = Grid.FirstChunk + int64(TileY) * Grid.NumTilesX + TileX;
    OutRegion.MinX       = static_cast<int32>(int64(TileX) * Tiles.Width);
    OutRegion.MinY       = static_cast<int32>(int64(TileY) * Tiles.Height);
    OutRegion.MaxX       = static_cast<int32>(Math::Min<int64>(int64(OutRegion.MinX) + Tiles.Width, Level.Width) - 1);
    OutRegion.MaxY       = static_cast<int32>(Math::Min<int64>(int64(OutRegion.MinY) + Tiles.Height, Level.Height) - 1);
    return true;
}

// A chunk of lines' header: its first line's y, which has to start one of the image's chunks
static bool ReadLineRegion(FBinaryReader& Reader, const FEXRImage& Image, int32 LinesPerChunk, FEXRChunkRegion& OutRegion)
{
    const FEXRBox& Window = Image.Header.DataWindow;
    const int32    FirstY = Reader.ReadInt32();
    if (Reader.HasError() || FirstY < Window.MinY || FirstY > Window.MaxY || (int64(FirstY) - Window.MinY) % LinesPerChunk != 0)
    {
        return false;
    }

    OutRegion.ChunkIndex = (int64(FirstY) - Window.MinY) / LinesPerChunk;
    OutRegion.MinX       = 0;
    OutRegion.MaxX       = Image.Levels[0].Width - 1;
    OutRegion.MinY       = FirstY - Window.MinY;
    OutRegion.MaxY       = static_cast<int32>(Math::Min<int64>(int64(OutRegion.MinY) + LinesPerChunk, Image.Levels[0].Height) - 1);
    return true;
}

// Decompresses a chunk into its level. Each line holds every channel sampled on it in turn, each channel's samples for the line together
static bool UnpackChunk(const FEXRHeader& Header, const FEXRChunkRegion& Region, const uint8* Packed, uint64 PackedSize, FEXRLevel& Level, TArray<uint8>& Unpacked, TArray<uint8>& Scratch)
{
    const FEXRBox& Window = Header.DataWindow;

    FEXRChunkLines ChunkLines;
    ChunkLines.Channels = &Header.Channels;
    ChunkLines.MinX     = Window.MinX + Region.MinX;
    ChunkLines.MaxX     = Window.MinX + Region.MaxX;
    ChunkLines.FirstY   = Window.MinY + Region.MinY;
    ChunkLines.LastY    = Window.MinY + Region.MaxY;

    uint64 UnpackedSize = 0;
    for (int32 Y = ChunkLines.FirstY; Y <= ChunkLines.LastY; ++Y)
    {
        for (const FEXRChannel& Channel : Header.Channels)
        {
            const bool bSampled = EXRCodecs::PositiveModulo(Y, Channel.YSampling) == 0;
            UnpackedSize += bSampled ? uint64(EXRCodecs::CountSamples(Channel.XSampling, ChunkLines.MinX, ChunkLines.MaxX)) * EXRCodecs::GetPixelSize(Channel.Type) : 0;
        }
    }

    if (UnpackedSize > uint64(TNumericLimits<int32>::Max()))
    {
        return false;
    }

    // A chunk compression didn't shrink is stored as it is
    const uint8* Lines = Packed;
    if (PackedSize != UnpackedSize)
    {
        if (Header.Compression == EEXRCompression::None || !Unpacked.TryResizeUninitialized(static_cast<int32>(UnpackedSize)) ||
            !DecompressChunk(Header.Compression, ChunkLines, Packed, PackedSize, Unpacked.Data(), UnpackedSize, Scratch))
        {
            return false;
        }

        Lines = Unpacked.Data();
    }

    for (int32 Y = ChunkLines.FirstY; Y <= ChunkLines.LastY; ++Y)
    {
        for (int32 Index = 0; Index < Header.Channels.Size(); ++Index)
        {
            const FEXRChannel& Channel = Header.Channels[Index];
            if (EXRCodecs::PositiveModulo(Y, Channel.YSampling) != 0)
            {
                continue;
            }

            const uint64 PixelSize = EXRCodecs::GetPixelSize(Channel.Type);
            const uint64 RowSize   = uint64(EXRCodecs::CountSamples(Channel.XSampling, ChunkLines.MinX, ChunkLines.MaxX)) * PixelSize;
            const uint64 Row       = uint64((int64(Y) - Window.MinY) / Channel.YSampling);
            const uint64 Column    = uint64(Region.MinX / Channel.XSampling);
            const uint64 Stride    = uint64(Level.Width / Channel.XSampling) * PixelSize;
            Memory::Memcpy(Level.ChannelData[Index].Data() + Row * Stride + Column * PixelSize, Lines, RowSize);
            Lines += RowSize;
        }
    }

    return true;
}

// Checks a part's header and sets up its levels and their samples, with how many chunks hold them and where each tiled level's start. What
// FileSize bytes can't unpack to is refused before there's memory made for it
static bool PreparePart(uint64 FileSize, FEXRImage& Image, TArray<FEXRLevelTiles>& OutLevelTiles, int64& OutNumChunks, FString& OutError)
{
    FEXRHeader& Header = Image.Header;
    const bool  bDeep  = IsDeep(Header.Type);
    const bool  bTiled = Header.Type == EEXRPartType::Tiled || Header.Type == EEXRPartType::DeepTiled;
    if (!bTiled)
    {
        Header.Tiles.Reset();
    }
    else if (!Header.Tiles.HasValue())
    {
        OutError = FString(TEXT("it's tiled but its header lacks the tiles attribute"));
        return false;
    }

    if (Header.Channels.IsEmpty())
    {
        OutError = FString(TEXT("it has no channels"));
        return false;
    }

    for (const FEXRBox* Checked : { &Header.DataWindow, &Header.DisplayWindow })
    {
        if (!IsValidWindow(*Checked))
        {
            OutError = FString::Printf(TEXT("its %s window, (%d, %d) to (%d, %d), isn't valid"), Checked == &Header.DataWindow ? TEXT("data") : TEXT("display"),
                Checked->MinX, Checked->MinY, Checked->MaxX, Checked->MaxY);
            return false;
        }
    }

    const FEXRBox& Window = Header.DataWindow;
    const int64    Width  = int64(Window.MaxX) - Window.MinX + 1;
    const int64    Height = int64(Window.MaxY) - Window.MinY + 1;
    if (!ImageMemory::CheckSize(Width, Height, OutError))
    {
        return false;
    }

    if (Header.Compression > EEXRCompression::ZSTD)
    {
        OutError = FString::Printf(TEXT("it uses compression %u, which OpenEXR doesn't define"), uint32(Header.Compression));
        return false;
    }

    // Deep data compresses only bytewise, line by line or in OpenEXR's ZSTD
    const EEXRCompression Compression = Header.Compression;
    if (bDeep && Compression != EEXRCompression::None && Compression != EEXRCompression::RLE && Compression != EEXRCompression::ZIPS &&
        Compression != EEXRCompression::ZIP && Compression != EEXRCompression::ZSTD)
    {
        OutError = FString::Printf(TEXT("it holds deep data in %s compression, which deep data can't use"), OpenEXR::GetCompressionName(Compression));
        return false;
    }

    for (const FEXRChannel& Channel : Header.Channels)
    {
        if ((bTiled || bDeep) && (Channel.XSampling != 1 || Channel.YSampling != 1))
        {
            OutError = FString::Printf(TEXT("channel %s is subsampled, which a %s part can't be"), *Channel.Name, bDeep ? TEXT("deep") : TEXT("tiled"));
            return false;
        }

        if (Channel.XSampling < 1 || Channel.YSampling < 1 || EXRCodecs::PositiveModulo(Window.MinX, Channel.XSampling) != 0 || EXRCodecs::PositiveModulo(Window.MinY, Channel.YSampling) != 0 ||
            Width % Channel.XSampling != 0 || Height % Channel.YSampling != 0)
        {
            OutError = FString::Printf(TEXT("channel %s is sampled in a way the data window doesn't divide into"), *Channel.Name);
            return false;
        }
    }

    // A chunk's sizes are 32-bit, those of a deep one's table of sample counts too; lines a channel isn't sampled on are left to the chunk
    const int64 ChunkWidth  = bTiled ? Math::Min<int64>(Header.Tiles.GetValue().Width, Width) : Width;
    const int64 ChunkHeight = Math::Min<int64>(bTiled ? Header.Tiles.GetValue().Height : GetLinesPerChunk(Compression), Height);
    int64       ChunkSize   = bDeep ? ChunkWidth * ChunkHeight * int64(sizeof(uint32)) : 0;
    for (int32 Index = 0; !bDeep && Index < Header.Channels.Size(); ++Index)
    {
        const FEXRChannel& Channel = Header.Channels[Index];
        ChunkSize += (ChunkWidth / Channel.XSampling) * (ChunkHeight / Channel.YSampling) * EXRCodecs::GetPixelSize(Channel.Type);
    }

    if (ChunkSize > int64(TNumericLimits<int32>::Max()))
    {
        OutError = FString::Printf(TEXT("a chunk of its %lld x %lld pixels holds more than the 2 GB one can"), Width, Height);
        return false;
    }

    if (bTiled)
    {
        AddTiledLevels(Image, Width, Height, OutLevelTiles, OutNumChunks);
    }
    else
    {
        FEXRLevel& Level = Image.Levels.Emplace();
        Level.Width  = static_cast<int32>(Width);
        Level.Height = static_cast<int32>(Height);
        OutNumChunks = (Height + GetLinesPerChunk(Header.Compression) - 1) / GetLinesPerChunk(Header.Compression);
    }

    if (bDeep && Width * Height > int64(TNumericLimits<int32>::Max()))
    {
        OutError = FString::Printf(TEXT("it holds deep data for %lld x %lld pixels, more than can be read"), Width, Height);
        return false;
    }

    // What every level's samples take, or a deep one's counts, whose samples are laid out once those are read
    const auto GetChannelSize = [&](const FEXRLevel& Level, const FEXRChannel& Channel)
    {
        return int64(Level.Width / Channel.XSampling) * (Level.Height / Channel.YSampling) * EXRCodecs::GetPixelSize(Channel.Type);
    };

    int64 TotalSize = 0;
    for (const FEXRLevel& Level : Image.Levels)
    {
        TotalSize += bDeep ? int64(Level.Width) * Level.Height * int64(sizeof(uint32)) : 0;
        for (int32 Index = 0; !bDeep && Index < Header.Channels.Size(); ++Index)
        {
            TotalSize += GetChannelSize(Level, Header.Channels[Index]);
        }
    }

    // OpenEXR's older writers cut short a deep part's uncompressed counts, which are read as zeros
    const int64 Ratio = bDeep && Compression == EEXRCompression::None ? 0 : GetLargestRatio(Compression);
    if (Ratio > 0 && uint64(TotalSize / Ratio) > FileSize)
    {
        OutError = FString::Printf(TEXT("its %lld x %lld pixels take %lld bytes, more than its file of %llu can hold"), Width, Height, TotalSize, FileSize);
        return false;
    }

    // Every sample and count is in one chunk or another, so none is set here
    bool bMemory = true;
    for (FEXRLevel& Level : Image.Levels)
    {
        Level.ChannelData.Resize(Header.Channels.Size());
        bMemory = bMemory && (!bDeep || Level.SampleCounts.TryResizeUninitialized(Level.Width * Level.Height));
        for (int32 Index = 0; !bDeep && bMemory && Index < Header.Channels.Size(); ++Index)
        {
            bMemory = Level.ChannelData[Index].TryResizeUninitialized(GetChannelSize(Level, Header.Channels[Index]));
        }
    }

    if (!bMemory)
    {
        OutError = FString::Printf(TEXT("there isn't memory for the %lld bytes its %lld x %lld pixels take"), TotalSize, Width, Height);
    }

    return bMemory;
}

// A deep chunk's place, its packed sample count table and samples, and the samples' unpacked size
struct FEXRDeepChunk
{
    FEXRChunkRegion Region;
    const uint8*    Table        = nullptr;
    uint64          TableSize    = 0;
    const uint8*    Samples      = nullptr;
    uint64          SamplesSize  = 0;
    uint64          UnpackedSize = 0;
};

static FEXRChunkLines GetChunkLines(const FEXRHeader& Header, const FEXRChunkRegion& Region, const TArray<FEXRChannel>& Channels)
{
    FEXRChunkLines Lines;
    Lines.Channels = &Channels;
    Lines.MinX     = Header.DataWindow.MinX + Region.MinX;
    Lines.MaxX     = Header.DataWindow.MinX + Region.MaxX;
    Lines.FirstY   = Header.DataWindow.MinY + Region.MinY;
    Lines.LastY    = Header.DataWindow.MinY + Region.MaxY;
    return Lines;
}

// Decodes a deep part: every chunk's sample counts first, which lay out each level's samples, then every chunk's samples into place. The
// count table holds, on each line, the number of samples up to and including each pixel; the samples follow line by line, each line every
// channel's in turn and each channel's pixel by pixel
static bool DecodeDeepPart(const uint8* Data, uint64 Size, int32 PartIndex, bool bMultipart, const TArray<uint64>& Offsets, const TArray<FEXRLevelTiles>& LevelTiles, FEXRImage& Image, FString& OutError)
{
    const FEXRHeader& Header        = Image.Header;
    const bool        bTiled        = Header.Tiles.HasValue();
    const int32       LinesPerChunk = GetLinesPerChunk(Header.Compression);
    const CHAR_T*     Compression   = OpenEXR::GetCompressionName(Header.Compression);

    // The count table compresses as lines of one 32-bit channel
    TArray<FEXRChannel> TableChannels;
    TableChannels.Emplace().Type = EEXRPixelType::UInt;

    TArray<FEXRDeepChunk> Chunks;
    TArray<bool>          Decoded;
    TArray<uint8>         Unpacked;
    TArray<uint8>         Scratch;
    Decoded.Reset(Offsets.Size(), false);

    for (uint64 Offset : Offsets)
    {
        FBinaryReader Chunk(Data, Size);
        Chunk.Seek(Offset);

        const bool     bPart   = !bMultipart || Chunk.ReadInt32() == PartIndex;
        FEXRDeepChunk& Deep    = Chunks.Emplace();
        const bool     bRegion = bTiled ? ReadTileRegion(Chunk, Image, LevelTiles, Deep.Region) : ReadLineRegion(Chunk, Image, LinesPerChunk, Deep.Region);
        Deep.TableSize    = Chunk.ReadUInt64();
        Deep.SamplesSize  = Chunk.ReadUInt64();
        Deep.UnpackedSize = Chunk.ReadUInt64();
        Deep.Table        = Chunk.ReadView(Deep.TableSize);
        Deep.Samples      = Chunk.ReadView(Deep.SamplesSize);
        if (!bPart || !bRegion || !Deep.Table || !Deep.Samples || Decoded[static_cast<int32>(Deep.Region.ChunkIndex)])
        {
            OutError = FString::Printf(TEXT("the chunk at offset %llu isn't valid"), static_cast<unsigned long long>(Offset));
            return false;
        }

        Decoded[static_cast<int32>(Deep.Region.ChunkIndex)] = true;

        const FEXRChunkRegion& Region    = Deep.Region;
        FEXRLevel&             Level     = Image.Levels[Region.LevelIndex];
        const int32            Width     = Region.MaxX - Region.MinX + 1;
        const int32            Height    = Region.MaxY - Region.MinY + 1;
        const uint64           TableSize = uint64(Width) * uint64(Height) * sizeof(uint32);

        // A table compression didn't shrink is stored as it is. Uncompressed, OpenEXR's older writers left a whole tile's room for an edge
        // tile's table, its counts packed at the start, so OpenEXR takes what it needs and fills a short one with zeros
        const uint8* Table = Deep.Table;
        if (Header.Compression == EEXRCompression::None && Deep.TableSize != TableSize)
        {
            Unpacked.Reset(static_cast<int32>(TableSize), 0);
            Memory::Memcpy(Unpacked.Data(), Deep.Table, Math::Min(Deep.TableSize, TableSize));
            Table = Unpacked.Data();
        }
        else if (Deep.TableSize != TableSize)
        {
            const FEXRChunkLines TableLines = GetChunkLines(Header, Region, TableChannels);
            if (!Unpacked.TryResizeUninitialized(static_cast<int32>(TableSize)) ||
                !DecompressChunk(Header.Compression, TableLines, Deep.Table, Deep.TableSize, Unpacked.Data(), TableSize, Scratch))
            {
                OutError = FString::Printf(TEXT("the %s sample counts of the chunk at offset %llu can't be decompressed"), Compression, static_cast<unsigned long long>(Offset));
                return false;
            }

            Table = Unpacked.Data();
        }

        for (int32 Y = 0; Y < Height; ++Y)
        {
            uint32 Previous = 0;
            for (int32 X = 0; X < Width; ++X)
            {
                uint32 Total = 0;
                Memory::Memcpy(&Total, Table + (uint64(Y) * Width + X) * sizeof(uint32), sizeof(uint32));
                if (Total < Previous || Total > uint32(TNumericLimits<int32>::Max()))
                {
                    OutError = FString::Printf(TEXT("the sample counts of the chunk at offset %llu don't add up"), static_cast<unsigned long long>(Offset));
                    return false;
                }

                Level.SampleCounts[(Region.MinY + Y) * Level.Width + Region.MinX + X] = Total - Previous;
                Previous = Total;
            }
        }
    }

    // Where each pixel's samples start in its level, and room for them all
    TArray<TArray<uint32>> PixelOffsets;
    PixelOffsets.Resize(Image.Levels.Size());
    for (int32 LevelIndex = 0; LevelIndex < Image.Levels.Size(); ++LevelIndex)
    {
        FEXRLevel&      Level   = Image.Levels[LevelIndex];
        TArray<uint32>& Starts  = PixelOffsets[LevelIndex];
        uint64          Samples = 0;
        if (!Starts.TryResizeUninitialized(Level.SampleCounts.Size()))
        {
            OutError = FString::Printf(TEXT("there isn't memory for its %d x %d pixels of deep data"), Level.Width, Level.Height);
            return false;
        }

        for (int32 Pixel = 0; Pixel < Level.SampleCounts.Size(); ++Pixel)
        {
            Starts[Pixel] = static_cast<uint32>(Math::Min<uint64>(Samples, TNumericLimits<uint32>::Max()));
            Samples      += Level.SampleCounts[Pixel];
        }

        for (int32 Index = 0; Index < Header.Channels.Size(); ++Index)
        {
            const uint64 ChannelSize = Samples * EXRCodecs::GetPixelSize(Header.Channels[Index].Type);
            if (ChannelSize > uint64(TNumericLimits<int32>::Max()))
            {
                OutError = FString::Printf(TEXT("channel %s holds more than 2 GB of samples"), *Header.Channels[Index].Name);
                return false;
            }

            if (!Level.ChannelData[Index].TryResizeUninitialized(static_cast<int64>(ChannelSize)))
            {
                OutError = FString::Printf(TEXT("there isn't memory for channel %s's %llu bytes of samples"), *Header.Channels[Index].Name, static_cast<unsigned long long>(ChannelSize));
                return false;
            }
        }
    }

    uint64 SampleSize = 0;
    for (const FEXRChannel& Channel : Header.Channels)
    {
        SampleSize += EXRCodecs::GetPixelSize(Channel.Type);
    }

    TArray<uint64> LineSamples;
    for (const FEXRDeepChunk& Deep : Chunks)
    {
        const FEXRChunkRegion& Region = Deep.Region;
        FEXRLevel&             Level  = Image.Levels[Region.LevelIndex];
        const int32            Height = Region.MaxY - Region.MinY + 1;

        uint64 UnpackedSize = 0;
        LineSamples.Reset(Height, 0ull);
        for (int32 Y = 0; Y < Height; ++Y)
        {
            for (int32 X = Region.MinX; X <= Region.MaxX; ++X)
            {
                LineSamples[Y] += Level.SampleCounts[(Region.MinY + Y) * Level.Width + X];
            }

            UnpackedSize += LineSamples[Y] * SampleSize;
        }

        if (UnpackedSize != Deep.UnpackedSize || UnpackedSize > uint64(TNumericLimits<int32>::Max()))
        {
            OutError = FString::Printf(TEXT("a deep chunk's samples, %llu bytes, don't match its sample counts"), static_cast<unsigned long long>(Deep.UnpackedSize));
            return false;
        }

        const uint8* Samples = Deep.Samples;
        if (Deep.SamplesSize != UnpackedSize)
        {
            FEXRChunkLines Lines = GetChunkLines(Header, Region, Header.Channels);
            Lines.DeepLineSamples = LineSamples.Data();

            if (Header.Compression == EEXRCompression::None || !Unpacked.TryResizeUninitialized(static_cast<int32>(UnpackedSize)) ||
                !DecompressChunk(Header.Compression, Lines, Deep.Samples, Deep.SamplesSize, Unpacked.Data(), UnpackedSize, Scratch))
            {
                OutError = FString::Printf(TEXT("the %s samples of lines %d to %d can't be decompressed"), Compression, Lines.FirstY, Lines.LastY);
                return false;
            }

            Samples = Unpacked.Data();
        }

        for (int32 Y = 0; Y < Height; ++Y)
        {
            const uint32 First = PixelOffsets[Region.LevelIndex][(Region.MinY + Y) * Level.Width + Region.MinX];
            for (int32 Index = 0; Index < Header.Channels.Size(); ++Index)
            {
                const uint64 PixelSize = EXRCodecs::GetPixelSize(Header.Channels[Index].Type);
                const uint64 Bytes     = LineSamples[Y] * PixelSize;
                Memory::Memcpy(Level.ChannelData[Index].Data() + uint64(First) * PixelSize, Samples, Bytes);
                Samples += Bytes;
            }
        }
    }

    return true;
}

// A part's chunk as the file holds it, and the lines or tile it says it is
struct FEXRPackedChunk
{
    FEXRChunkRegion Region;
    const uint8*    Packed     = nullptr;
    uint64          PackedSize = 0;
};

// Decodes every chunk of a part, several at once, as no two hold the same lines. Each says which lines or tile it holds, so they're placed
// by that, whatever order the file stores them in; of the chunks that can't be decoded, the first in that order is the one named
static bool DecodePart(const uint8* Data, uint64 Size, int32 PartIndex, bool bMultipart, const TArray<uint64>& Offsets, const TArray<FEXRLevelTiles>& LevelTiles, FEXRImage& Image, FString& OutError)
{
    const FEXRHeader& Header        = Image.Header;
    const bool        bTiled        = Header.Tiles.HasValue();
    const int32       LinesPerChunk = GetLinesPerChunk(Header.Compression);
    if (IsDeep(Header.Type))
    {
        return DecodeDeepPart(Data, Size, PartIndex, bMultipart, Offsets, LevelTiles, Image, OutError);
    }

    TArray<bool>            Found;
    TArray<FEXRPackedChunk> Chunks;
    FString                 InvalidChunk;
    Found.Reset(Offsets.Size(), false);
    Chunks.Reserve(Offsets.Size());
    for (uint64 Offset : Offsets)
    {
        FBinaryReader Chunk(Data, Size);
        Chunk.Seek(Offset);

        // A multi-part file's chunks start with their part's number
        const bool bPart = !bMultipart || Chunk.ReadInt32() == PartIndex;

        FEXRPackedChunk Read;
        const bool  bRegion    = bTiled ? ReadTileRegion(Chunk, Image, LevelTiles, Read.Region) : ReadLineRegion(Chunk, Image, LinesPerChunk, Read.Region);
        const int32 PackedSize = Chunk.ReadInt32();
        Read.Packed     = PackedSize >= 0 ? Chunk.ReadView(static_cast<uint64>(PackedSize)) : nullptr;
        Read.PackedSize = uint64(Math::Max(PackedSize, 0));
        if (!bPart || !bRegion || !Read.Packed || Found[static_cast<int32>(Read.Region.ChunkIndex)])
        {
            InvalidChunk = FString::Printf(TEXT("the chunk at offset %llu isn't valid"), static_cast<unsigned long long>(Offset));
            break;
        }

        Found[static_cast<int32>(Read.Region.ChunkIndex)] = true;
        Chunks.Add(Read);
    }

    FCriticalSection FailedCS;
    int32            Failed = Chunks.Size();
    Tasks::ParallelForRange(Chunks.Size(), [&](int32 Begin, int32 End)
    {
        TArray<uint8> Unpacked;
        TArray<uint8> Scratch;
        for (int32 Index = Begin; Index < End; ++Index)
        {
            const FEXRPackedChunk& Chunk = Chunks[Index];
            if (!UnpackChunk(Header, Chunk.Region, Chunk.Packed, Chunk.PackedSize, Image.Levels[Chunk.Region.LevelIndex], Unpacked, Scratch))
            {
                SCOPED_LOCK(FailedCS);
                Failed = Math::Min(Failed, Index);
                return;
            }
        }
    });

    if (Failed < Chunks.Size())
    {
        const FEXRChunkRegion& Region      = Chunks[Failed].Region;
        const FEXRLevel&       Level       = Image.Levels[Region.LevelIndex];
        const CHAR_T*          Compression = OpenEXR::GetCompressionName(Header.Compression);
        OutError = bTiled ?
            FString::Printf(TEXT("the %s tile at %d, %d of level %d, %d can't be decompressed"), Compression, Region.MinX, Region.MinY, Level.LevelX, Level.LevelY) :
            FString::Printf(TEXT("the %s chunk of lines %d to %d can't be decompressed"), Compression, Header.DataWindow.MinY + Region.MinY, Header.DataWindow.MinY + Region.MaxY);
        return false;
    }

    OutError = InvalidChunk.IsEmpty() ? OutError : InvalidChunk;
    return InvalidChunk.IsEmpty();
}

bool OpenEXR::IsEXR(const uint8* Data, uint64 Size)
{
    FBinaryReader Reader(Data, Size);
    return Reader.ReadUInt32() == EXR_MAGIC && !Reader.HasError();
}

bool OpenEXR::Read(const uint8* Data, uint64 Size, FEXRFile& OutFile, FString& OutError)
{
    TRACE_SCOPE(TEXT("OpenEXR: read"));
    OutFile = FEXRFile();

    FBinaryReader Reader(Data, Size);
    if (Reader.ReadUInt32() != EXR_MAGIC)
    {
        OutError = FString(TEXT("it isn't an OpenEXR file"));
        return false;
    }

    const uint32 Version = Reader.ReadUInt32();
    if ((Version & 0xFF) != EXR_VERSION || (Version & ~(0xFFu | EXR_KNOWN_FLAGS)) != 0)
    {
        OutError = FString::Printf(TEXT("it's OpenEXR version %u with flags 0x%X, which the reader doesn't know"), Version & 0xFF, Version & ~0xFFu);
        return false;
    }

    const bool bMultipart = (Version & EXR_MULTIPART_FLAG) != 0;
    if (bMultipart && (Version & EXR_TILED_FLAG) != 0)
    {
        OutError = FString(TEXT("it has several parts but sets the flag of a single tiled one"));
        return false;
    }

    // A multi-part file's headers follow each other, ended by an empty one
    TArray<FEXRHeaderStorage> Storage;
    do
    {
        if (bMultipart && !OutFile.Parts.IsEmpty() && Reader.GetRemaining() > 0 && Reader.GetData()[Reader.Tell()] == 0)
        {
            Reader.Skip(1);
            break;
        }

        FEXRImage& Part = OutFile.Parts.Emplace();
        if (!ReadHeader(Reader, Part.Header, Storage.Emplace(), OutError))
        {
            OutError = bMultipart ? FString::Printf(TEXT("part %d: %s"), OutFile.Parts.Size() - 1, *OutError) : OutError;
            return false;
        }
    }
    while (bMultipart);

    TArray<TArray<FEXRLevelTiles>> LevelTiles;
    TArray<TArray<uint64>>         Offsets;
    LevelTiles.Resize(OutFile.Parts.Size());
    Offsets.Resize(OutFile.Parts.Size());

    int64 NumChunks = 0;
    for (int32 PartIndex = 0; PartIndex < OutFile.Parts.Size(); ++PartIndex)
    {
        // An ordinary single-part file is stored as its tiled flag says, whatever type its header names, since programs that make one kind of
        // file from another leave that behind. In others the type attribute says it, and the flags have to allow it: deep data only with the
        // non-image flag, and a single part with that flag only deep
        FEXRHeader& Header     = OutFile.Parts[PartIndex].Header;
        const bool  bTiledFlag = (Version & EXR_TILED_FLAG) != 0;
        const bool  bDeepFlag  = (Version & EXR_NON_IMAGE_FLAG) != 0;
        const bool  bOrdinary  = !bMultipart && !bDeepFlag;
        if (bOrdinary)
        {
            Header.Type = bTiledFlag ? EEXRPartType::Tiled : EEXRPartType::Scanline;
        }

        if ((!bMultipart && bTiledFlag && Header.Type != EEXRPartType::Tiled) || (!bDeepFlag && IsDeep(Header.Type)) ||
            (!bMultipart && bDeepFlag && !IsDeep(Header.Type)))
        {
            OutError = bMultipart ? FString::Printf(TEXT("part %d's type doesn't match the file's flags"), PartIndex) : FString(TEXT("its type doesn't match its flags"));
            return false;
        }

        if (bMultipart && (!Storage[PartIndex].bType || Storage[PartIndex].ChunkCount < 0))
        {
            OutError = FString::Printf(TEXT("part %d's header lacks a type OpenEXR defines or the chunkCount every part needs"), PartIndex);
            return false;
        }

        int64 PartChunks = 0;
        if (!PreparePart(Size, OutFile.Parts[PartIndex], LevelTiles[PartIndex], PartChunks, OutError))
        {
            OutError = bMultipart ? FString::Printf(TEXT("part %d: %s"), PartIndex, *OutError) : OutError;
            return false;
        }

        if (!bOrdinary && Storage[PartIndex].ChunkCount >= 0 && Storage[PartIndex].ChunkCount != PartChunks)
        {
            OutError = FString::Printf(TEXT("part %d's chunkCount of %lld doesn't match the %lld chunks its size needs"), PartIndex,
                static_cast<long long>(Storage[PartIndex].ChunkCount), static_cast<long long>(PartChunks));
            return false;
        }

        NumChunks += PartChunks;
        if (NumChunks > int64(Reader.GetRemaining() / sizeof(uint64)) || NumChunks > int64(TNumericLimits<int32>::Max()))
        {
            OutError = FString(TEXT("its offset table ends early"));
            return false;
        }

        Offsets[PartIndex].Resize(static_cast<int32>(PartChunks));
    }

    // Each part's offset table, in the parts' order
    bool bValidTables = true;
    for (TArray<uint64>& PartOffsets : Offsets)
    {
        for (uint64& Offset : PartOffsets)
        {
            Offset       = Reader.ReadUInt64();
            bValidTables = bValidTables && Offset >= Reader.Tell() && Offset < Size;
        }
    }

    // Tables a writer didn't finish are rebuilt from the chunks, as OpenEXR's own reader does
    if (!bValidTables && !RebuildOffsets(Data, Size, Reader.Tell(), OutFile, bMultipart, Offsets))
    {
        OutError = FString(TEXT("its offset table is damaged and its chunks don't follow each other"));
        return false;
    }

    for (int32 PartIndex = 0; PartIndex < OutFile.Parts.Size(); ++PartIndex)
    {
        if (!DecodePart(Data, Size, PartIndex, bMultipart, Offsets[PartIndex], LevelTiles[PartIndex], OutFile.Parts[PartIndex], OutError))
        {
            OutError = bMultipart ? FString::Printf(TEXT("part %d: %s"), PartIndex, *OutError) : OutError;
            return false;
        }
    }

    return true;
}

bool OpenEXR::Flatten(const FEXRImage& Deep, FEXRImage& OutFlat, FString& OutError)
{
    OutFlat        = FEXRImage();
    OutFlat.Header = Deep.Header;
    OutFlat.Header.Type = Deep.Header.Tiles.HasValue() ? EEXRPartType::Tiled : EEXRPartType::Scanline;
    for (FEXRChannel& Channel : OutFlat.Header.Channels)
    {
        Channel.Type = EEXRPixelType::Float;
    }

    const int32 NumChannels = Deep.Header.Channels.Size();
    const int32 Depth       = FindChannel(Deep, FString(TEXT("Z")));
    const int32 DepthBack   = FindChannel(Deep, FString(TEXT("ZBack")));
    const int32 Alpha       = FindChannel(Deep, FString(TEXT("A")));

    TArray<TArray64<float>> Values;
    TArray<float>         Outputs;
    TArray<uint32>        Order;
    Values.Resize(NumChannels);
    Outputs.Resize(NumChannels);

    for (int32 LevelIndex = 0; LevelIndex < Deep.Levels.Size(); ++LevelIndex)
    {
        const FEXRLevel& Source = Deep.Levels[LevelIndex];
        FEXRLevel&       Level  = OutFlat.Levels.Emplace();
        Level.LevelX = Source.LevelX;
        Level.LevelY = Source.LevelY;
        Level.Width  = Source.Width;
        Level.Height = Source.Height;
        Level.ChannelData.Resize(NumChannels);

        for (int32 Index = 0; Index < NumChannels; ++Index)
        {
            GetChannelFloats(Deep, Index, Values[Index], LevelIndex);
            if (!Level.ChannelData[Index].TryResizeUninitialized(int64(Source.SampleCounts.Size()) * int64(sizeof(float))))
            {
                OutError = FString::Printf(TEXT("there isn't memory to composite its %d x %d pixels of deep data"), Source.Width, Source.Height);
                return false;
            }
        }

        uint32 First = 0;
        for (int32 Pixel = 0; Pixel < Source.SampleCounts.Size(); ++Pixel)
        {
            Order.Clear();
            for (uint32 Sample = 0; Sample < Source.SampleCounts[Pixel]; ++Sample)
            {
                Order.Add(First + Sample);
            }

            First += Source.SampleCounts[Pixel];

            // OpenEXR sorts by Z, then ZBack, then the order they're stored in
            if (Depth >= 0)
            {
                Order.SortWithPredicate([&](uint32 Left, uint32 Right)
                {
                    const TArray64<float>& Back = Values[DepthBack >= 0 ? DepthBack : Depth];
                    if (Values[Depth][Left] != Values[Depth][Right])
                    {
                        return Values[Depth][Left] < Values[Depth][Right];
                    }

                    return Back[Left] != Back[Right] ? Back[Left] < Back[Right] : Left < Right;
                });
            }

            for (float& Output : Outputs)
            {
                Output = 0.0f;
            }

            for (uint32 Sample : Order)
            {
                const float Covered = Alpha >= 0 ? Outputs[Alpha] : (Sample == Order[0] ? 0.0f : 1.0f);
                if (Covered >= 1.0f)
                {
                    break;
                }

                for (int32 Index = 0; Index < NumChannels; ++Index)
                {
                    Outputs[Index] += (1.0f - Covered) * Values[Index][Sample];
                }
            }

            for (int32 Index = 0; Index < NumChannels; ++Index)
            {
                Memory::Memcpy(Level.ChannelData[Index].Data() + Pixel * sizeof(float), &Outputs[Index], sizeof(float));
            }
        }
    }

    return true;
}

int32 OpenEXR::FindLevel(const FEXRImage& Image, int32 LevelX, int32 LevelY)
{
    for (int32 Index = 0; Index < Image.Levels.Size(); ++Index)
    {
        if (Image.Levels[Index].LevelX == LevelX && Image.Levels[Index].LevelY == LevelY)
        {
            return Index;
        }
    }

    return -1;
}

int32 OpenEXR::FindChannel(const FEXRImage& Image, const FString& Name)
{
    for (int32 Index = 0; Index < Image.Header.Channels.Size(); ++Index)
    {
        if (Image.Header.Channels[Index].Name.Equals(Name))
        {
            return Index;
        }
    }

    return -1;
}

void OpenEXR::GetChannelFloats(const FEXRImage& Image, int32 ChannelIndex, TArray64<float>& OutValues, int32 LevelIndex)
{
    const EEXRPixelType    Type    = Image.Header.Channels[ChannelIndex].Type;
    const TArray64<uint8>& Samples = Image.Levels[LevelIndex].ChannelData[ChannelIndex];
    const int64            Count   = Samples.Size() / EXRCodecs::GetPixelSize(Type);

    OutValues.Resize(Count);
    ConvertSamples(Type, Samples.Data(), 0, Count, OutValues.Data());
}

void OpenEXR::ConvertSamples(EEXRPixelType Type, const uint8* Samples, int64 First, int64 Count, float* OutValues)
{
    const uint8* Source = Samples + First * EXRCodecs::GetPixelSize(Type);
    if (Type == EEXRPixelType::Half)
    {
        FFloat16::ToFloats(reinterpret_cast<const uint16*>(Source), OutValues, Count);
        return;
    }

    if (Type == EEXRPixelType::Float)
    {
        Memory::Memcpy(OutValues, Source, uint64(Count) * sizeof(float));
        return;
    }

    for (int64 Index = 0; Index < Count; ++Index)
    {
        uint32 Value = 0;
        Memory::Memcpy(&Value, Source + Index * 4, sizeof(uint32));
        OutValues[Index] = static_cast<float>(Value);
    }
}

const CHAR_T* OpenEXR::GetCompressionName(EEXRCompression Compression)
{
    switch (Compression)
    {
        case EEXRCompression::None:     return TEXT("no");
        case EEXRCompression::RLE:      return TEXT("RLE");
        case EEXRCompression::ZIPS:     return TEXT("ZIPS");
        case EEXRCompression::ZIP:      return TEXT("ZIP");
        case EEXRCompression::PIZ:      return TEXT("PIZ");
        case EEXRCompression::PXR24:    return TEXT("PXR24");
        case EEXRCompression::B44:      return TEXT("B44");
        case EEXRCompression::B44A:     return TEXT("B44A");
        case EEXRCompression::DWAA:     return TEXT("DWAA");
        case EEXRCompression::DWAB:     return TEXT("DWAB");
        case EEXRCompression::HTJ2K256: return TEXT("HTJ2K256");
        case EEXRCompression::HTJ2K32:  return TEXT("HTJ2K32");
        case EEXRCompression::LJ2K:     return TEXT("LJ2K");
        case EEXRCompression::ZSTD:     return TEXT("ZSTD");
        default:                        return TEXT("an unknown");
    }
}
