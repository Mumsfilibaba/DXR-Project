#include "Core/Math/Float.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Templates/NumericLimits.h"
#include "SourceFormats/BinaryReader.h"
#include "SourceFormats/Compression.h"
#include "SourceFormats/OpenEXR.h"
#include "SourceFormats/OpenEXRCodecs.h"

// 20000630, the bytes 76 2F 31 01
static constexpr uint32 EXRMagic   = 20000630;
static constexpr uint32 EXRVersion = 2;

// The flags above the version number
static constexpr uint32 EXRTiledFlag     = 0x200;
static constexpr uint32 EXRNonImageFlag  = 0x800;
static constexpr uint32 EXRMultipartFlag = 0x1000;
static constexpr uint32 EXRKnownFlags    = 0x200 | 0x400 | 0x800 | 0x1000;

// A chunk of lines starts with its first line's y and its data's size; a tile with its column and row among its level's tiles, its level's
// numbers across and down, and its data's size
static constexpr uint64 LineChunkHeaderSize = 8;
static constexpr uint64 TileChunkHeaderSize = 20;

// OpenEXR's limit on a tile's width and height
static constexpr uint32 MaxTileSize = 0x7FFFFFFF / 4;

// Where a tiled level's tiles start among the image's chunks, and how many it has across and down
struct FEXRLevelTiles
{
    int64 FirstChunk = 0;
    int64 NumTilesX  = 0;
    int64 NumTilesY  = 0;
};

// What a header says about how its part is stored, beyond FEXRHeader: the chunk count multi-part files give, and whether a type is named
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

static bool IsDecoded(EEXRCompression Compression)
{
    return Compression <= EEXRCompression::DWAB || Compression == EEXRCompression::ZSTD;
}

static int32 GetPixelSize(EEXRPixelType Type)
{
    return Type == EEXRPixelType::Half ? 2 : 4;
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

    return !Reader.HasError() && Reader.ReadUInt8() == 0 && Attribute.Type.Equals(TEXT("chlist"));
}

static bool ReadTileDesc(const FEXRAttribute& Attribute, FEXRTileDesc& OutTiles)
{
    FBinaryReader Reader(Attribute.Value.Data(), static_cast<uint64>(Attribute.Value.Size()));
    const uint32 Width     = Reader.ReadUInt32();
    const uint32 Height    = Reader.ReadUInt32();
    const uint8  Mode      = Reader.ReadUInt8();
    const uint8  LevelMode = Mode & 0x0F;
    const uint8  Rounding  = Mode >> 4;

    if (Reader.HasError() || !Attribute.Type.Equals(TEXT("tiledesc")) || Width == 0 || Height == 0 || Width > MaxTileSize || Height > MaxTileSize ||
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

static bool ReadChromaticities(const FEXRAttribute& Attribute, FEXRChromaticities& OutChromaticities)
{
    FBinaryReader Reader(Attribute.Value.Data(), static_cast<uint64>(Attribute.Value.Size()));
    for (FEXRChromaticity* Point : { &OutChromaticities.Red, &OutChromaticities.Green, &OutChromaticities.Blue, &OutChromaticities.White })
    {
        Point->X = Reader.ReadFloat();
        Point->Y = Reader.ReadFloat();
    }

    return !Reader.HasError() && Attribute.Type.Equals(TEXT("chromaticities"));
}

static bool ReadChromaticity(const FEXRAttribute& Attribute, FEXRChromaticity& OutPoint)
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
            bValid            = ReadPartType(Attribute, OutHeader.Type);
            OutStorage.bType = true;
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

// RLE: a negative count is that many literal bytes, any other count repeats the next byte count + 1 times
static bool DecodeRLE(const uint8* Input, uint64 InputSize, uint8* Output, uint64 OutputSize)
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

// RLE and ZIP store each byte as its difference from the one before, plus 128, with the bytes' even and odd halves split apart
static void UndoPredictorAndSplit(uint8* Bytes, uint64 Size, uint8* Output)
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
    Scratch.Resize(static_cast<int32>(OutputSize));

    switch (Compression)
    {
        case EEXRCompression::RLE:
            if (!DecodeRLE(Packed, PackedSize, Scratch.Data(), OutputSize))
            {
                return false;
            }

            UndoPredictorAndSplit(Scratch.Data(), OutputSize, Output);
            return true;

        case EEXRCompression::ZIPS:
        case EEXRCompression::ZIP:
            if (!Inflate::DecompressZlib(Packed, PackedSize, Scratch.Data(), OutputSize))
            {
                return false;
            }

            UndoPredictorAndSplit(Scratch.Data(), OutputSize, Output);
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

        const bool   bTiled     = File.Parts[PartIndex].Header.Tiles.HasValue();
        const uint64 HeaderSize = (bTiled ? TileChunkHeaderSize : LineChunkHeaderSize) + (bMultipart ? sizeof(int32) : 0);
        if (!Reader.Seek(Offset + HeaderSize - sizeof(int32)))
        {
            return false;
        }

        const int32 PackedSize = Reader.ReadInt32();
        if (Reader.HasError() || PackedSize < 0 || static_cast<uint64>(PackedSize) > Size - Offset - HeaderSize)
        {
            return false;
        }

        InOutOffsets[PartIndex][NumFound[PartIndex]++] = Offset;
        Offset += HeaderSize + static_cast<uint64>(PackedSize);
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
            UnpackedSize += bSampled ? uint64(EXRCodecs::CountSamples(Channel.XSampling, ChunkLines.MinX, ChunkLines.MaxX)) * GetPixelSize(Channel.Type) : 0;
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
        Unpacked.Resize(static_cast<int32>(UnpackedSize));
        if (Header.Compression == EEXRCompression::None || !DecompressChunk(Header.Compression, ChunkLines, Packed, PackedSize, Unpacked.Data(), UnpackedSize, Scratch))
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

            const uint64 PixelSize = GetPixelSize(Channel.Type);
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

// Checks a part's header and sets up its levels and their samples, with how many chunks hold them and where each tiled level's start
static bool PreparePart(FEXRImage& Image, TArray<FEXRLevelTiles>& OutLevelTiles, int64& OutNumChunks, FString& OutError)
{
    FEXRHeader& Header = Image.Header;
    if (Header.Type == EEXRPartType::DeepScanline || Header.Type == EEXRPartType::DeepTiled)
    {
        OutError = FString(TEXT("it holds deep data, which the reader doesn't read yet"));
        return false;
    }

    const bool bTiled = Header.Type == EEXRPartType::Tiled;
    if (!bTiled)
    {
        Header.Tiles.Reset();
    }
    else if (!Header.Tiles.HasValue())
    {
        OutError = FString(TEXT("it's tiled but its header lacks the tiles attribute"));
        return false;
    }

    const FEXRBox& Window = Header.DataWindow;
    const int64    Width  = int64(Window.MaxX) - Window.MinX + 1;
    const int64    Height = int64(Window.MaxY) - Window.MinY + 1;
    if (Width <= 0 || Height <= 0 || Header.Channels.IsEmpty())
    {
        OutError = FString(TEXT("its data window or channel list is empty"));
        return false;
    }

    if (!IsDecoded(Header.Compression))
    {
        OutError = FString::Printf(TEXT("it uses %s compression, which the reader doesn't decode yet"), OpenEXR::GetCompressionName(Header.Compression));
        return false;
    }

    for (const FEXRChannel& Channel : Header.Channels)
    {
        if (bTiled && (Channel.XSampling != 1 || Channel.YSampling != 1))
        {
            OutError = FString::Printf(TEXT("channel %s is subsampled, which a tiled file can't be"), *Channel.Name);
            return false;
        }

        if (Channel.XSampling < 1 || Channel.YSampling < 1 || EXRCodecs::PositiveModulo(Window.MinX, Channel.XSampling) != 0 || EXRCodecs::PositiveModulo(Window.MinY, Channel.YSampling) != 0 ||
            Width % Channel.XSampling != 0 || Height % Channel.YSampling != 0)
        {
            OutError = FString::Printf(TEXT("channel %s is sampled in a way the data window doesn't divide into"), *Channel.Name);
            return false;
        }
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

    for (FEXRLevel& Level : Image.Levels)
    {
        Level.ChannelData.Resize(Header.Channels.Size());
        for (int32 Index = 0; Index < Header.Channels.Size(); ++Index)
        {
            const FEXRChannel& Channel     = Header.Channels[Index];
            const int64        ChannelSize = int64(Level.Width / Channel.XSampling) * (Level.Height / Channel.YSampling) * GetPixelSize(Channel.Type);
            if (ChannelSize > int64(TNumericLimits<int32>::Max()))
            {
                OutError = FString::Printf(TEXT("channel %s holds more than 2 GB"), *Channel.Name);
                return false;
            }

            Level.ChannelData[Index].Resize(static_cast<int32>(ChannelSize));
        }
    }

    return true;
}

// Decodes every chunk of a part. Each says which lines or tile it holds, so they're placed by that, whatever order the file stores them in
static bool DecodePart(const uint8* Data, uint64 Size, int32 PartIndex, bool bMultipart, const TArray<uint64>& Offsets, const TArray<FEXRLevelTiles>& LevelTiles, FEXRImage& Image, FString& OutError)
{
    const FEXRHeader& Header        = Image.Header;
    const bool        bTiled        = Header.Tiles.HasValue();
    const int32       LinesPerChunk = GetLinesPerChunk(Header.Compression);

    TArray<bool>  Decoded;
    TArray<uint8> Unpacked;
    TArray<uint8> Scratch;
    Decoded.Reset(Offsets.Size(), false);

    for (uint64 Offset : Offsets)
    {
        FBinaryReader Chunk(Data, Size);
        Chunk.Seek(Offset);

        // A multi-part file's chunks start with their part's number
        const bool bPart = !bMultipart || Chunk.ReadInt32() == PartIndex;

        FEXRChunkRegion Region;
        const bool   bRegion    = bTiled ? ReadTileRegion(Chunk, Image, LevelTiles, Region) : ReadLineRegion(Chunk, Image, LinesPerChunk, Region);
        const int32  PackedSize = Chunk.ReadInt32();
        const uint8* Packed     = PackedSize >= 0 ? Chunk.ReadView(static_cast<uint64>(PackedSize)) : nullptr;
        if (!bPart || !bRegion || !Packed || Decoded[static_cast<int32>(Region.ChunkIndex)])
        {
            OutError = FString::Printf(TEXT("the chunk at offset %llu isn't valid"), static_cast<unsigned long long>(Offset));
            return false;
        }

        Decoded[static_cast<int32>(Region.ChunkIndex)] = true;

        FEXRLevel& Level = Image.Levels[Region.LevelIndex];
        if (!UnpackChunk(Header, Region, Packed, uint64(PackedSize), Level, Unpacked, Scratch))
        {
            const CHAR_T* Compression = OpenEXR::GetCompressionName(Header.Compression);
            OutError = bTiled ?
                FString::Printf(TEXT("the %s tile at %d, %d of level %d, %d can't be decompressed"), Compression, Region.MinX, Region.MinY, Level.LevelX, Level.LevelY) :
                FString::Printf(TEXT("the %s chunk of lines %d to %d can't be decompressed"), Compression, Header.DataWindow.MinY + Region.MinY, Header.DataWindow.MinY + Region.MaxY);
            return false;
        }
    }

    return true;
}

bool OpenEXR::IsEXR(const uint8* Data, uint64 Size)
{
    FBinaryReader Reader(Data, Size);
    return Reader.ReadUInt32() == EXRMagic && !Reader.HasError();
}

bool OpenEXR::Read(const uint8* Data, uint64 Size, FEXRFile& OutFile, FString& OutError)
{
    OutFile = FEXRFile();

    FBinaryReader Reader(Data, Size);
    if (Reader.ReadUInt32() != EXRMagic)
    {
        OutError = FString(TEXT("it isn't an OpenEXR file"));
        return false;
    }

    const uint32 Version = Reader.ReadUInt32();
    if ((Version & 0xFF) != EXRVersion || (Version & ~(0xFFu | EXRKnownFlags)) != 0)
    {
        OutError = FString::Printf(TEXT("it's OpenEXR version %u with flags 0x%X, which the reader doesn't know"), Version & 0xFF, Version & ~0xFFu);
        return false;
    }

    const bool bMultipart = (Version & EXRMultipartFlag) != 0;
    if (bMultipart && (Version & EXRTiledFlag) != 0)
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
        // A single-part file says how it's stored with its flags, and a type attribute, if it has one, has to agree
        FEXRHeader&        Header   = OutFile.Parts[PartIndex].Header;
        const EEXRPartType FlagType = (Version & EXRNonImageFlag) ? ((Version & EXRTiledFlag) ? EEXRPartType::DeepTiled : EEXRPartType::DeepScanline) :
                                                                    ((Version & EXRTiledFlag) ? EEXRPartType::Tiled : EEXRPartType::Scanline);
        if (!bMultipart && Storage[0].bType && Header.Type != FlagType)
        {
            OutError = FString(TEXT("its type attribute doesn't match its flags"));
            return false;
        }

        Header.Type = bMultipart ? Header.Type : FlagType;

        if (bMultipart && (!Storage[PartIndex].bType || Storage[PartIndex].ChunkCount < 0))
        {
            OutError = FString::Printf(TEXT("part %d's header lacks the type or chunkCount every part needs"), PartIndex);
            return false;
        }

        int64 PartChunks = 0;
        if (!PreparePart(OutFile.Parts[PartIndex], LevelTiles[PartIndex], PartChunks, OutError))
        {
            OutError = bMultipart ? FString::Printf(TEXT("part %d: %s"), PartIndex, *OutError) : OutError;
            return false;
        }

        if (Storage[PartIndex].ChunkCount >= 0 && Storage[PartIndex].ChunkCount != PartChunks)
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

void OpenEXR::GetChannelFloats(const FEXRImage& Image, int32 ChannelIndex, TArray<float>& OutValues, int32 LevelIndex)
{
    const FEXRChannel&   Channel = Image.Header.Channels[ChannelIndex];
    const TArray<uint8>& Samples = Image.Levels[LevelIndex].ChannelData[ChannelIndex];
    const int32          Count   = Samples.Size() / GetPixelSize(Channel.Type);

    OutValues.Resize(Count);
    for (int32 Index = 0; Index < Count; ++Index)
    {
        if (Channel.Type == EEXRPixelType::Half)
        {
            FFloat16 Half;
            Memory::Memcpy(&Half.Encoded, Samples.Data() + Index * 2, sizeof(uint16));
            OutValues[Index] = Half.GetFloat();
        }
        else if (Channel.Type == EEXRPixelType::Float)
        {
            Memory::Memcpy(&OutValues[Index], Samples.Data() + Index * 4, sizeof(float));
        }
        else
        {
            uint32 Value = 0;
            Memory::Memcpy(&Value, Samples.Data() + Index * 4, sizeof(uint32));
            OutValues[Index] = static_cast<float>(Value);
        }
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
