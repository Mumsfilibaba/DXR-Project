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

// A chunk starts with its first line's y and its data's size
static constexpr uint64 ChunkHeaderSize = 8;

static int32 GetLinesPerChunk(EEXRCompression Compression)
{
    switch (Compression)
    {
        case EEXRCompression::ZIP:
        case EEXRCompression::PXR24: return 16;
        case EEXRCompression::PIZ:
        case EEXRCompression::B44:
        case EEXRCompression::B44A:
        case EEXRCompression::DWAA:  return 32;
        case EEXRCompression::DWAB:  return 256;
        default:                     return 1;
    }
}

static bool IsDecoded(EEXRCompression Compression)
{
    return Compression == EEXRCompression::None || Compression == EEXRCompression::RLE || Compression == EEXRCompression::ZIPS || Compression == EEXRCompression::ZIP ||
        Compression == EEXRCompression::PIZ || Compression == EEXRCompression::DWAA || Compression == EEXRCompression::DWAB;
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

static bool ReadHeader(FBinaryReader& Reader, FEXRHeader& OutHeader, FString& OutError)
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

        case EEXRCompression::DWAA:
        case EEXRCompression::DWAB:
            return EXRCodecs::DecompressDWA(Lines, Packed, PackedSize, Output, OutputSize);

        default:
            return false;
    }
}

// Rebuilds a damaged offset table by walking the chunks from the end of the table, each one's header giving where the next starts
static bool RebuildOffsets(const uint8* Data, uint64 Size, uint64 TableEnd, TArray<uint64>& InOutOffsets)
{
    FBinaryReader Reader(Data, Size);
    uint64 Offset = TableEnd;
    for (uint64& ChunkOffset : InOutOffsets)
    {
        if (!Reader.Seek(Offset))
        {
            return false;
        }

        Reader.ReadInt32();
        const int32 PackedSize = Reader.ReadInt32();
        if (Reader.HasError() || PackedSize < 0 || static_cast<uint64>(PackedSize) > Size - Offset - ChunkHeaderSize)
        {
            return false;
        }

        ChunkOffset = Offset;
        Offset     += ChunkHeaderSize + static_cast<uint64>(PackedSize);
    }

    return true;
}

bool OpenEXR::IsEXR(const uint8* Data, uint64 Size)
{
    FBinaryReader Reader(Data, Size);
    return Reader.ReadUInt32() == EXRMagic && !Reader.HasError();
}

bool OpenEXR::Read(const uint8* Data, uint64 Size, FEXRImage& OutImage, FString& OutError)
{
    OutImage = FEXRImage();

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

    if ((Version & (EXRMultipartFlag | EXRNonImageFlag | EXRTiledFlag)) != 0)
    {
        OutError = FString::Printf(TEXT("it %s, which the reader doesn't read yet"),
            (Version & EXRMultipartFlag) ? TEXT("has several parts") : (Version & EXRNonImageFlag) ? TEXT("holds deep data") : TEXT("is tiled"));
        return false;
    }

    FEXRHeader& Header = OutImage.Header;
    if (!ReadHeader(Reader, Header, OutError))
    {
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
        OutError = FString::Printf(TEXT("it uses %s compression, which the reader doesn't decode yet"), GetCompressionName(Header.Compression));
        return false;
    }

    OutImage.Width  = static_cast<int32>(Width);
    OutImage.Height = static_cast<int32>(Height);
    OutImage.ChannelData.Resize(Header.Channels.Size());

    for (int32 Index = 0; Index < Header.Channels.Size(); ++Index)
    {
        const FEXRChannel& Channel = Header.Channels[Index];
        if (Channel.XSampling < 1 || Channel.YSampling < 1 || EXRCodecs::PositiveModulo(Window.MinX, Channel.XSampling) != 0 || EXRCodecs::PositiveModulo(Window.MinY, Channel.YSampling) != 0 ||
            Width % Channel.XSampling != 0 || Height % Channel.YSampling != 0)
        {
            OutError = FString::Printf(TEXT("channel %s is sampled in a way the data window doesn't divide into"), *Channel.Name);
            return false;
        }

        const int64 ChannelSize = (Width / Channel.XSampling) * (Height / Channel.YSampling) * GetPixelSize(Channel.Type);
        if (ChannelSize > int64(TNumericLimits<int32>::Max()))
        {
            OutError = FString::Printf(TEXT("channel %s holds more than 2 GB"), *Channel.Name);
            return false;
        }

        OutImage.ChannelData[Index].Resize(static_cast<int32>(ChannelSize));
    }

    const int32 LinesPerChunk = GetLinesPerChunk(Header.Compression);
    const int32 NumChunks     = static_cast<int32>((Height + LinesPerChunk - 1) / LinesPerChunk);

    TArray<uint64> Offsets;
    Offsets.Resize(NumChunks);

    bool bValidTable = true;
    for (uint64& Offset : Offsets)
    {
        Offset      = Reader.ReadUInt64();
        bValidTable = bValidTable && Offset >= Reader.Tell() && Offset < Size;
    }

    if (Reader.HasError())
    {
        OutError = FString(TEXT("its offset table ends early"));
        return false;
    }

    // A table a writer didn't finish is rebuilt from the chunks, as OpenEXR's own reader does
    const uint64 TableEnd = Reader.Tell();
    if (!bValidTable && !RebuildOffsets(Data, Size, TableEnd, Offsets))
    {
        OutError = FString(TEXT("its offset table is damaged and its chunks don't follow each other"));
        return false;
    }

    TArray<bool>  Decoded;
    TArray<uint8> Unpacked;
    TArray<uint8> Scratch;
    Decoded.Reset(NumChunks, false);

    for (uint64 Offset : Offsets)
    {
        FBinaryReader Chunk(Data, Size);
        Chunk.Seek(Offset);

        const int32  FirstY     = Chunk.ReadInt32();
        const int32  PackedSize = Chunk.ReadInt32();
        const uint8* Packed     = PackedSize >= 0 ? Chunk.ReadView(static_cast<uint64>(PackedSize)) : nullptr;

        const int64 ChunkIndex = (int64(FirstY) - Window.MinY) / LinesPerChunk;
        if (!Packed || FirstY < Window.MinY || FirstY > Window.MaxY || (int64(FirstY) - Window.MinY) % LinesPerChunk != 0 || Decoded[static_cast<int32>(ChunkIndex)])
        {
            OutError = FString::Printf(TEXT("the chunk at offset %llu isn't valid"), static_cast<unsigned long long>(Offset));
            return false;
        }

        Decoded[static_cast<int32>(ChunkIndex)] = true;

        const int32 LastY = static_cast<int32>(Math::Min<int64>(int64(FirstY) + LinesPerChunk - 1, Window.MaxY));

        uint64 UnpackedSize = 0;
        for (int32 Y = FirstY; Y <= LastY; ++Y)
        {
            for (const FEXRChannel& Channel : Header.Channels)
            {
                UnpackedSize += EXRCodecs::PositiveModulo(Y, Channel.YSampling) == 0 ? uint64(Width / Channel.XSampling) * GetPixelSize(Channel.Type) : 0;
            }
        }

        // A chunk compression didn't shrink is stored as it is
        const uint8* Lines = Packed;
        if (uint64(PackedSize) != UnpackedSize)
        {
            FEXRChunkLines ChunkLines;
            ChunkLines.Channels = &Header.Channels;
            ChunkLines.MinX     = Window.MinX;
            ChunkLines.MaxX     = Window.MaxX;
            ChunkLines.FirstY   = FirstY;
            ChunkLines.LastY    = LastY;

            Unpacked.Resize(static_cast<int32>(UnpackedSize));
            if (Header.Compression == EEXRCompression::None || !DecompressChunk(Header.Compression, ChunkLines, Packed, uint64(PackedSize), Unpacked.Data(), UnpackedSize, Scratch))
            {
                OutError = FString::Printf(TEXT("the %s chunk of lines %d to %d can't be decompressed"), GetCompressionName(Header.Compression), FirstY, LastY);
                return false;
            }

            Lines = Unpacked.Data();
        }

        // Each line holds every channel sampled on it in turn, each channel's samples for the line together
        for (int32 Y = FirstY; Y <= LastY; ++Y)
        {
            for (int32 Index = 0; Index < Header.Channels.Size(); ++Index)
            {
                const FEXRChannel& Channel = Header.Channels[Index];
                if (EXRCodecs::PositiveModulo(Y, Channel.YSampling) != 0)
                {
                    continue;
                }

                const uint64 RowSize = uint64(Width / Channel.XSampling) * GetPixelSize(Channel.Type);
                const uint64 Row     = uint64((int64(Y) - Window.MinY) / Channel.YSampling);
                Memory::Memcpy(OutImage.ChannelData[Index].Data() + Row * RowSize, Lines, RowSize);
                Lines += RowSize;
            }
        }
    }

    return true;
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

void OpenEXR::GetChannelFloats(const FEXRImage& Image, int32 ChannelIndex, TArray<float>& OutValues)
{
    const FEXRChannel&   Channel = Image.Header.Channels[ChannelIndex];
    const TArray<uint8>& Samples = Image.ChannelData[ChannelIndex];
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
        case EEXRCompression::None:  return TEXT("no");
        case EEXRCompression::RLE:   return TEXT("RLE");
        case EEXRCompression::ZIPS:  return TEXT("ZIPS");
        case EEXRCompression::ZIP:   return TEXT("ZIP");
        case EEXRCompression::PIZ:   return TEXT("PIZ");
        case EEXRCompression::PXR24: return TEXT("PXR24");
        case EEXRCompression::B44:   return TEXT("B44");
        case EEXRCompression::B44A:  return TEXT("B44A");
        case EEXRCompression::DWAA:  return TEXT("DWAA");
        case EEXRCompression::DWAB:  return TEXT("DWAB");
        default:                     return TEXT("an unknown");
    }
}
