#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Templates/NumericLimits.h"
#include "SourceFormats/BinaryReader.h"
#include "SourceFormats/HTJ2K.h"
#include "SourceFormats/HTJ2KInternal.h"

#include <bit>

// A JPEG 2000 (ITU-T T.800) codestream of HT code blocks (T.814): markers, the geometry of tiles, components, resolutions, subbands, precincts
// and code blocks, packet headers, dequantization, the 5/3 wavelet, the colour transform and the nonlinearities. The geometry and packet order
// follow the standard; the packet headers, lifting and conversions follow OpenJPH (BSD-2-Clause, Copyright Aous Naman, Kakadu Software and the
// University of New South Wales, see LICENSE-OpenJPH.md), with which OpenEXR writes these codestreams

static constexpr uint16 MarkerSOC = 0xFF4F;
static constexpr uint16 MarkerCAP = 0xFF50;
static constexpr uint16 MarkerSIZ = 0xFF51;
static constexpr uint16 MarkerCOD = 0xFF52;
static constexpr uint16 MarkerCOC = 0xFF53;
static constexpr uint16 MarkerQCD = 0xFF5C;
static constexpr uint16 MarkerQCC = 0xFF5D;
static constexpr uint16 MarkerRGN = 0xFF5E;
static constexpr uint16 MarkerPOC = 0xFF5F;
static constexpr uint16 MarkerPPM = 0xFF60;
static constexpr uint16 MarkerPPT = 0xFF61;
static constexpr uint16 MarkerNLT = 0xFF76;
static constexpr uint16 MarkerSOT = 0xFF90;
static constexpr uint16 MarkerSOP = 0xFF91;
static constexpr uint16 MarkerEPH = 0xFF92;
static constexpr uint16 MarkerSOD = 0xFF93;
static constexpr uint16 MarkerEOC = 0xFFD9;

// Part 2's markers, for extensions this decoder doesn't read
static constexpr uint16 FirstPart2Marker = 0xFF70;
static constexpr uint16 LastPart2Marker  = 0xFF7F;

// Code block styles: vertically causal context, HT blocks, and HT mixed with Part 1 ones
static constexpr uint8 StyleCausal = 0x08;
static constexpr uint8 StyleHT     = 0x40;
static constexpr uint8 StyleMixed  = 0x80;

// The nonlinearities: none, and the binary complement, which codes negative integers' magnitudes the way positive ones are
static constexpr uint8 NonlinearityNone       = 0;
static constexpr uint8 NonlinearityComplement = 3;

static constexpr uint16 AllComponents = 0xFFFF;
static constexpr int32  MaxLevels     = 32;

struct FJ2KCoding
{
    uint8 NumLevels   = 5;
    uint8 BlockWidth  = 6;
    uint8 BlockHeight = 6;
    uint8 BlockStyle  = 0;
    bool  bReversible = true;

    /** @brief Each resolution's precinct size as a power of 2 */
    uint8 PrecinctWidths[MaxLevels + 1];
    uint8 PrecinctHeights[MaxLevels + 1];
};

struct FJ2KQuantization
{
    /** @brief 0 for none, 1 for derived and 2 for expounded step sizes */
    uint8 Style     = 0;
    uint8 GuardBits = 1;

    /** @brief Per subband in order, LL then each resolution's HL, LH and HH: an exponent << 3 without quantization, epsilon << 11 | mu with */
    TArray<uint16> Steps;
};

struct FJ2KComponentInfo
{
    uint8            BitDepth = 8;
    bool             bSigned  = false;
    uint8            XR       = 1;
    uint8            YR       = 1;
    FJ2KCoding       Coding;
    FJ2KQuantization Quantization;
    uint8            Nonlinearity = NonlinearityNone;
};

struct FJ2KHeader
{
    uint32 Width       = 0;
    uint32 Height      = 0;
    uint32 X0          = 0;
    uint32 Y0          = 0;
    uint32 TileWidth   = 0;
    uint32 TileHeight  = 0;
    uint32 TileX0      = 0;
    uint32 TileY0      = 0;
    uint8  Progression = 0;
    bool   bColorTransform = false;
    bool   bSOP        = false;
    bool   bEPH        = false;
    TArray<FJ2KComponentInfo> Components;
};

struct FJ2KBlock
{
    /** @brief The block's samples in its band */
    int32 X0 = 0;
    int32 Y0 = 0;
    int32 X1 = 0;
    int32 Y1 = 0;

    uint32        MissingMSBs = 0;
    uint32        NumPasses   = 0;
    uint32        Lengths[2]  = {};
    TArray<uint8> Data;
};

struct FJ2KBand
{
    /** @brief 0 for LL, 1 for HL, 2 for LH and 3 for HH */
    int32 Type = 0;
    int32 X0   = 0;
    int32 Y0   = 0;
    int32 X1   = 0;
    int32 Y1   = 0;

    /** @brief The code block size as a power of 2, and the grid of blocks the band covers */
    int32 BlockWidth  = 0;
    int32 BlockHeight = 0;
    int32 FirstBlockX = 0;
    int32 FirstBlockY = 0;
    int32 NumBlocksX  = 0;
    int32 NumBlocksY  = 0;

    uint32            Kmax = 0;
    TArray<FJ2KBlock> Blocks;
};

struct FJ2KResolution
{
    int32 X0 = 0;
    int32 Y0 = 0;
    int32 X1 = 0;
    int32 Y1 = 0;

    /** @brief The precinct size as a power of 2, and the grid of precincts the resolution covers */
    int32 PrecinctWidth   = 15;
    int32 PrecinctHeight  = 15;
    int32 FirstPrecinctX  = 0;
    int32 FirstPrecinctY  = 0;
    int32 NumPrecinctsX   = 0;
    int32 NumPrecinctsY   = 0;

    TArray<FJ2KBand> Bands;
};

struct FJ2KTileComponent
{
    int32                  X0 = 0;
    int32                  Y0 = 0;
    int32                  X1 = 0;
    int32                  Y1 = 0;
    TArray<FJ2KResolution> Resolutions;
};

// A packet's place in the tile, and the keys that order it in the codestream's progression
struct FJ2KPacket
{
    int32 Component  = 0;
    int32 Resolution = 0;
    int32 PrecinctX  = 0;
    int32 PrecinctY  = 0;
    int64 Keys[4]    = {};
};

static int64 FloorDivPow2(int64 Value, int32 Shift)
{
    return Value >> Shift;
}

static int64 CeilDivPow2(int64 Value, int32 Shift)
{
    return -((-Value) >> Shift);
}

static int64 CeilDiv(int64 Value, int64 Divisor)
{
    return (Value + Divisor - 1) / Divisor;
}

static uint32 Log2Ceil(uint32 Value)
{
    const uint32 Floor = 31 - static_cast<uint32>(std::countl_zero(Value));
    return Floor + ((Value & (Value - 1)) ? 1 : 0);
}

static void ReadCodingStyle(FBinaryReader& Reader, bool bPrecincts, FJ2KCoding& OutCoding)
{
    OutCoding.NumLevels   = Reader.ReadUInt8();
    OutCoding.BlockWidth  = static_cast<uint8>(Reader.ReadUInt8() + 2);
    OutCoding.BlockHeight = static_cast<uint8>(Reader.ReadUInt8() + 2);
    OutCoding.BlockStyle  = Reader.ReadUInt8();
    OutCoding.bReversible = Reader.ReadUInt8() == 1;
    for (int32 Level = 0; Level <= MaxLevels; ++Level)
    {
        const uint8 Size = (bPrecincts && Level <= OutCoding.NumLevels) ? Reader.ReadUInt8() : 0xFF;
        OutCoding.PrecinctWidths[Level]  = static_cast<uint8>(Size & 0xF);
        OutCoding.PrecinctHeights[Level] = static_cast<uint8>(Size >> 4);
    }
}

static void ReadQuantization(FBinaryReader& Reader, uint64 End, FJ2KQuantization& OutQuantization)
{
    const uint8 Style = Reader.ReadUInt8();
    OutQuantization.Style     = Style & 0x1F;
    OutQuantization.GuardBits = Style >> 5;
    OutQuantization.Steps.Clear();
    while (!Reader.HasError() && Reader.Tell() < End)
    {
        OutQuantization.Steps.Add(OutQuantization.Style == 0 ? Reader.ReadUInt8() : Reader.ReadUInt16BE());
    }
}

// The main header's markers, leaving the reader at the first tile part
static bool ReadMainHeader(FBinaryReader& Reader, FJ2KHeader& OutHeader, FString& OutError)
{
    if (Reader.ReadUInt16BE() != MarkerSOC)
    {
        OutError = FString(TEXT("the codestream doesn't start with SOC"));
        return false;
    }

    bool bSize   = false;
    bool bCoding = false;
    bool bSteps  = false;
    TArray<bool> bComponentCoding;
    TArray<bool> bComponentSteps;
    TArray<int32> Nonlinearities;

    while (!Reader.HasError())
    {
        const uint64 Start  = Reader.Tell();
        const uint16 Marker = Reader.ReadUInt16BE();
        if (Marker == MarkerSOT)
        {
            Reader.Seek(Start);
            break;
        }

        const uint16 Length = Reader.ReadUInt16BE();
        const uint64 End    = Reader.Tell() + Length - 2;
        if (Length < 2 || End > Reader.GetSize())
        {
            OutError = FString::Printf(TEXT("its marker 0x%04X has a length past the codestream's end"), Marker);
            return false;
        }

        const int32 NumComponents = OutHeader.Components.Size();
        if (Marker == MarkerSIZ)
        {
            Reader.ReadUInt16BE();
            OutHeader.Width      = Reader.ReadUInt32BE();
            OutHeader.Height     = Reader.ReadUInt32BE();
            OutHeader.X0         = Reader.ReadUInt32BE();
            OutHeader.Y0         = Reader.ReadUInt32BE();
            OutHeader.TileWidth  = Reader.ReadUInt32BE();
            OutHeader.TileHeight = Reader.ReadUInt32BE();
            OutHeader.TileX0     = Reader.ReadUInt32BE();
            OutHeader.TileY0     = Reader.ReadUInt32BE();

            const uint16 Count = Reader.ReadUInt16BE();
            OutHeader.Components.Resize(Count);
            for (FJ2KComponentInfo& Component : OutHeader.Components)
            {
                const uint8 Depth  = Reader.ReadUInt8();
                Component.BitDepth = static_cast<uint8>((Depth & 0x7F) + 1);
                Component.bSigned  = (Depth & 0x80) != 0;
                Component.XR       = Reader.ReadUInt8();
                Component.YR       = Reader.ReadUInt8();
            }

            bComponentCoding.Reset(Count, false);
            bComponentSteps.Reset(Count, false);
            Nonlinearities.Reset(Count, -1);
            bSize = true;
        }
        else if (Marker == MarkerCOD)
        {
            const uint8 Style = Reader.ReadUInt8();
            OutHeader.Progression     = Reader.ReadUInt8();
            const uint16 Layers       = Reader.ReadUInt16BE();
            OutHeader.bColorTransform = Reader.ReadUInt8() != 0;
            OutHeader.bSOP            = (Style & 0x2) != 0;
            OutHeader.bEPH            = (Style & 0x4) != 0;

            FJ2KCoding Coding;
            ReadCodingStyle(Reader, (Style & 0x1) != 0, Coding);
            for (int32 Index = 0; Index < NumComponents; ++Index)
            {
                OutHeader.Components[Index].Coding = bComponentCoding[Index] ? OutHeader.Components[Index].Coding : Coding;
            }

            if (Layers != 1)
            {
                OutError = FString::Printf(TEXT("it has %u quality layers, where this decoder reads one"), Layers);
                return false;
            }

            bCoding = true;
        }
        else if (Marker == MarkerCOC)
        {
            const int32 Index = NumComponents < 257 ? Reader.ReadUInt8() : Reader.ReadUInt16BE();
            const uint8 Style = Reader.ReadUInt8();
            if (Index >= NumComponents)
            {
                OutError = FString(TEXT("its COC marker names a component it doesn't have"));
                return false;
            }

            ReadCodingStyle(Reader, (Style & 0x1) != 0, OutHeader.Components[Index].Coding);
            bComponentCoding[Index] = true;
        }
        else if (Marker == MarkerQCD)
        {
            FJ2KQuantization Quantization;
            ReadQuantization(Reader, End, Quantization);
            for (int32 Index = 0; Index < NumComponents; ++Index)
            {
                OutHeader.Components[Index].Quantization = bComponentSteps[Index] ? OutHeader.Components[Index].Quantization : Quantization;
            }

            bSteps = true;
        }
        else if (Marker == MarkerQCC)
        {
            const int32 Index = NumComponents < 257 ? Reader.ReadUInt8() : Reader.ReadUInt16BE();
            if (Index >= NumComponents)
            {
                OutError = FString(TEXT("its QCC marker names a component it doesn't have"));
                return false;
            }

            ReadQuantization(Reader, End, OutHeader.Components[Index].Quantization);
            bComponentSteps[Index] = true;
        }
        else if (Marker == MarkerNLT)
        {
            const uint16 Index = Reader.ReadUInt16BE();
            Reader.ReadUInt8();
            const uint8 Type = Reader.ReadUInt8();
            if (Type != NonlinearityNone && Type != NonlinearityComplement)
            {
                OutError = FString::Printf(TEXT("it uses nonlinearity type %u, which this decoder doesn't read yet"), Type);
                return false;
            }

            for (int32 Component = 0; Component < NumComponents; ++Component)
            {
                // A component's own NLT outranks the one for all
                if ((Index == AllComponents && Nonlinearities[Component] < 0) || Index == Component)
                {
                    OutHeader.Components[Component].Nonlinearity = Type;
                    Nonlinearities[Component] = Index == AllComponents ? -1 : Component;
                }
            }
        }
        else if (Marker == MarkerPOC || Marker == MarkerRGN || Marker == MarkerPPM || (Marker >= FirstPart2Marker && Marker <= LastPart2Marker))
        {
            OutError = FString::Printf(TEXT("it uses marker 0x%04X, which this decoder doesn't read"), Marker);
            return false;
        }

        Reader.Seek(End);
    }

    if (Reader.HasError() || !bSize || !bCoding || !bSteps || OutHeader.Components.IsEmpty() || OutHeader.TileWidth == 0 || OutHeader.TileHeight == 0 ||
        OutHeader.X0 >= OutHeader.Width || OutHeader.Y0 >= OutHeader.Height)
    {
        OutError = FString(TEXT("its main header is incomplete or not valid"));
        return false;
    }

    for (const FJ2KComponentInfo& Component : OutHeader.Components)
    {
        const uint8 Style = Component.Coding.BlockStyle;
        if (Component.XR == 0 || Component.YR == 0 || Component.Coding.NumLevels > MaxLevels || Component.Coding.BlockWidth + Component.Coding.BlockHeight > 12 ||
            Component.Coding.BlockWidth > 10 || Component.Coding.BlockHeight > 10 || Component.BitDepth > 38)
        {
            OutError = FString(TEXT("a component's coding parameters aren't valid"));
            return false;
        }

        if ((Style & StyleHT) == 0 || (Style & StyleMixed) != 0)
        {
            OutError = FString(TEXT("it has JPEG 2000 Part 1 code blocks, where this decoder reads HT ones"));
            return false;
        }

        if (!Component.Coding.bReversible)
        {
            OutError = FString(TEXT("it uses the irreversible 9/7 wavelet, which this decoder doesn't read yet"));
            return false;
        }

        // Above the lowest resolution a precinct has to be at least 2 wide and high, a code block's room in each band being half of it
        for (int32 Level = 1; Level <= Component.Coding.NumLevels; ++Level)
        {
            if (Component.Coding.PrecinctWidths[Level] == 0 || Component.Coding.PrecinctHeights[Level] == 0)
            {
                OutError = FString(TEXT("a component's precincts aren't valid"));
                return false;
            }
        }
    }

    return true;
}

// The resolutions, subbands and code blocks of one component in one tile, after the standard's B.5 to B.7
static void BuildTileComponent(const FJ2KComponentInfo& Info, int64 TileX0, int64 TileY0, int64 TileX1, int64 TileY1, FJ2KTileComponent& OutComponent)
{
    OutComponent.X0 = static_cast<int32>(CeilDiv(TileX0, Info.XR));
    OutComponent.Y0 = static_cast<int32>(CeilDiv(TileY0, Info.YR));
    OutComponent.X1 = static_cast<int32>(CeilDiv(TileX1, Info.XR));
    OutComponent.Y1 = static_cast<int32>(CeilDiv(TileY1, Info.YR));

    const FJ2KCoding& Coding    = Info.Coding;
    const int32       NumLevels = Coding.NumLevels;
    OutComponent.Resolutions.Resize(NumLevels + 1);
    for (int32 Level = 0; Level <= NumLevels; ++Level)
    {
        FJ2KResolution& Resolution = OutComponent.Resolutions[Level];
        const int32     Down       = NumLevels - Level;
        Resolution.X0 = static_cast<int32>(CeilDivPow2(OutComponent.X0, Down));
        Resolution.Y0 = static_cast<int32>(CeilDivPow2(OutComponent.Y0, Down));
        Resolution.X1 = static_cast<int32>(CeilDivPow2(OutComponent.X1, Down));
        Resolution.Y1 = static_cast<int32>(CeilDivPow2(OutComponent.Y1, Down));

        Resolution.PrecinctWidth  = Coding.PrecinctWidths[Level];
        Resolution.PrecinctHeight = Coding.PrecinctHeights[Level];
        Resolution.FirstPrecinctX = static_cast<int32>(FloorDivPow2(Resolution.X0, Resolution.PrecinctWidth));
        Resolution.FirstPrecinctY = static_cast<int32>(FloorDivPow2(Resolution.Y0, Resolution.PrecinctHeight));
        Resolution.NumPrecinctsX  = Resolution.X1 > Resolution.X0 ? static_cast<int32>(CeilDivPow2(Resolution.X1, Resolution.PrecinctWidth)) - Resolution.FirstPrecinctX : 0;
        Resolution.NumPrecinctsY  = Resolution.Y1 > Resolution.Y0 ? static_cast<int32>(CeilDivPow2(Resolution.Y1, Resolution.PrecinctHeight)) - Resolution.FirstPrecinctY : 0;

        // Bands from the tile component: the level's LL, or its HL, LH and HH, each offset by half a sample the way it's high-passed
        const int32 FirstBand = Level == 0 ? 0 : 1;
        const int32 LastBand  = Level == 0 ? 0 : 3;
        const int32 BandDown  = Level == 0 ? NumLevels : NumLevels - Level + 1;
        for (int32 Type = FirstBand; Type <= LastBand; ++Type)
        {
            FJ2KBand& Band = Resolution.Bands.Emplace();
            const int64 OffsetX = (Type == 1 || Type == 3) ? (int64(1) << (BandDown - 1)) : 0;
            const int64 OffsetY = (Type == 2 || Type == 3) ? (int64(1) << (BandDown - 1)) : 0;
            Band.Type = Type;
            Band.X0   = static_cast<int32>(CeilDivPow2(OutComponent.X0 - OffsetX, BandDown));
            Band.Y0   = static_cast<int32>(CeilDivPow2(OutComponent.Y0 - OffsetY, BandDown));
            Band.X1   = static_cast<int32>(CeilDivPow2(OutComponent.X1 - OffsetX, BandDown));
            Band.Y1   = static_cast<int32>(CeilDivPow2(OutComponent.Y1 - OffsetY, BandDown));

            // Code blocks never reach past a precinct, which in a band is half the resolution's size
            Band.BlockWidth  = Math::Min<int32>(Coding.BlockWidth, Resolution.PrecinctWidth - (Level > 0 ? 1 : 0));
            Band.BlockHeight = Math::Min<int32>(Coding.BlockHeight, Resolution.PrecinctHeight - (Level > 0 ? 1 : 0));
            Band.FirstBlockX = static_cast<int32>(FloorDivPow2(Band.X0, Band.BlockWidth));
            Band.FirstBlockY = static_cast<int32>(FloorDivPow2(Band.Y0, Band.BlockHeight));
            Band.NumBlocksX  = Band.X1 > Band.X0 ? static_cast<int32>(CeilDivPow2(Band.X1, Band.BlockWidth)) - Band.FirstBlockX : 0;
            Band.NumBlocksY  = Band.Y1 > Band.Y0 ? static_cast<int32>(CeilDivPow2(Band.Y1, Band.BlockHeight)) - Band.FirstBlockY : 0;

            // Without quantization the exponent gives the magnitude's bits, with it the step's epsilon
            const FJ2KQuantization& Quantization = Info.Quantization;
            const int32             StepIndex    = Level == 0 ? 0 : (Level - 1) * 3 + Type;
            const uint16            Step         = Quantization.Steps.IsEmpty() ? 0 : Quantization.Steps[Math::Min(StepIndex, Quantization.Steps.Size() - 1)];
            const uint32            Exponent     = Quantization.Style == 0 ? (Step >> 3) : (Step >> 11);
            Band.Kmax = (Exponent == 0 ? 0 : Exponent - 1) + Quantization.GuardBits;

            Band.Blocks.Resize(Band.NumBlocksX * Band.NumBlocksY);
            for (int32 Y = 0; Y < Band.NumBlocksY; ++Y)
            {
                for (int32 X = 0; X < Band.NumBlocksX; ++X)
                {
                    FJ2KBlock& Block = Band.Blocks[Y * Band.NumBlocksX + X];
                    Block.X0 = Math::Max(Band.X0, (Band.FirstBlockX + X) << Band.BlockWidth);
                    Block.Y0 = Math::Max(Band.Y0, (Band.FirstBlockY + Y) << Band.BlockHeight);
                    Block.X1 = Math::Min(Band.X1, (Band.FirstBlockX + X + 1) << Band.BlockWidth);
                    Block.Y1 = Math::Min(Band.Y1, (Band.FirstBlockY + Y + 1) << Band.BlockHeight);
                }
            }
        }
    }
}

// Reads a packet header's bits, skipping the bit stuffed after each 0xFF, from a cursor into the tile's data
class FPacketBitReader
{
public:
    FPacketBitReader(const TArray<uint8>& InData, int64& InCursor)
        : Data(InData)
        , Cursor(InCursor)
    {
    }

    bool ReadBit(uint32& OutBit)
    {
        if (NumBits == 0 && !Refill())
        {
            return false;
        }

        OutBit = (Byte >> --NumBits) & 1;
        return true;
    }

    bool ReadBits(int32 Count, uint32& OutBits)
    {
        OutBits = 0;
        for (int32 Index = 0; Index < Count; ++Index)
        {
            uint32 Bit = 0;
            if (!ReadBit(Bit))
            {
                return false;
            }

            OutBits = (OutBits << 1) | Bit;
        }

        return true;
    }

    // Ends the header: a byte after 0xFF is consumed, whose first bit is the stuffed one
    void Terminate()
    {
        if (bUnstuff && Cursor < Data.Size())
        {
            ++Cursor;
        }

        bUnstuff = false;
        NumBits  = 0;
    }

private:
    bool Refill()
    {
        if (Cursor >= Data.Size())
        {
            return false;
        }

        Byte     = Data[static_cast<int32>(Cursor++)];
        NumBits  = bUnstuff ? 7 : 8;
        bUnstuff = Byte == 0xFF;
        return true;
    }

    const TArray<uint8>& Data;
    int64&               Cursor;
    uint32               Byte     = 0;
    int32                NumBits  = 0;
    bool                 bUnstuff = false;
};

// A tag tree over a grid of code blocks, as OpenJPH keeps it: one node array per level, the root above the coarsest
class FTagTree
{
public:
    FTagTree(int32 InWidth, int32 InHeight, int32 InNumLevels)
        : Width(InWidth)
        , NumLevels(InNumLevels)
    {
        Values.Resize(NumLevels + 1);
        Received.Resize(NumLevels + 1);
        for (int32 Level = 0; Level <= NumLevels; ++Level)
        {
            const int32 Count = ((InWidth + (1 << Level) - 1) >> Level) * ((InHeight + (1 << Level) - 1) >> Level);
            Values[Level].Reset(Math::Max(Count, 1), 0);
            Received[Level].Reset(Math::Max(Count, 1), 0);
        }
    }

    uint8& Value(int32 X, int32 Y, int32 Level)
    {
        return Values[Level][(X >> Level) + (Y >> Level) * ((Width + (1 << Level) - 1) >> Level)];
    }

    uint8& WasReceived(int32 X, int32 Y, int32 Level)
    {
        return Received[Level][(X >> Level) + (Y >> Level) * ((Width + (1 << Level) - 1) >> Level)];
    }

private:
    int32                 Width;
    int32                 NumLevels;
    TArray<TArray<uint8>> Values;
    TArray<TArray<uint8>> Received;
};

// The code blocks of a band a precinct covers, as indices into the band's grid
static void GetPrecinctBlocks(const FJ2KResolution& Resolution, const FJ2KBand& Band, int32 Level, int32 PrecinctX, int32 PrecinctY, int32& OutX0, int32& OutY0, int32& OutX1, int32& OutY1)
{
    const int32 ShiftX = Resolution.PrecinctWidth - (Level > 0 ? 1 : 0) - Band.BlockWidth;
    const int32 ShiftY = Resolution.PrecinctHeight - (Level > 0 ? 1 : 0) - Band.BlockHeight;
    OutX0 = Math::Max(PrecinctX << ShiftX, Band.FirstBlockX) - Band.FirstBlockX;
    OutY0 = Math::Max(PrecinctY << ShiftY, Band.FirstBlockY) - Band.FirstBlockY;
    OutX1 = Math::Min((PrecinctX + 1) << ShiftX, Band.FirstBlockX + Band.NumBlocksX) - Band.FirstBlockX;
    OutY1 = Math::Min((PrecinctY + 1) << ShiftY, Band.FirstBlockY + Band.NumBlocksY) - Band.FirstBlockY;
}

// One packet: its header's inclusion, missing bit planes, passes and lengths for each code block of the precinct, as OpenJPH's precinct::parse
// reads them, then the blocks' data
static bool ReadPacket(const FJ2KHeader& Header, FJ2KResolution& Resolution, int32 Level, int32 PrecinctX, int32 PrecinctY, const TArray<uint8>& Data, int64& Cursor)
{
    // A packet may start with an SOP marker and its sequence number
    if (Header.bSOP && Cursor + 6 <= Data.Size() && Data[static_cast<int32>(Cursor)] == (MarkerSOP >> 8) && Data[static_cast<int32>(Cursor + 1)] == (MarkerSOP & 0xFF))
    {
        Cursor += 6;
    }

    FPacketBitReader Bits(Data, Cursor);
    bool             bEmpty = true;
    bool             bFirst = true;
    for (FJ2KBand& Band : Resolution.Bands)
    {
        int32 BlockX0 = 0;
        int32 BlockY0 = 0;
        int32 BlockX1 = 0;
        int32 BlockY1 = 0;
        GetPrecinctBlocks(Resolution, Band, Level, PrecinctX, PrecinctY, BlockX0, BlockY0, BlockX1, BlockY1);
        const int32 Width  = BlockX1 - BlockX0;
        const int32 Height = BlockY1 - BlockY0;
        if (Width <= 0 || Height <= 0)
        {
            continue;
        }

        // The first bit says whether the packet holds anything
        uint32 Bit = 0;
        if (bFirst)
        {
            if (!Bits.ReadBit(Bit))
            {
                return false;
            }

            bFirst = false;
            bEmpty = Bit == 0;
            if (bEmpty)
            {
                break;
            }
        }

        const int32 NumLevels = 1 + static_cast<int32>(Math::Max(Log2Ceil(uint32(Width)), Log2Ceil(uint32(Height))));
        FTagTree    Inclusion(Width, Height, NumLevels);
        FTagTree    MissingMSBs(Width, Height, NumLevels);
        for (int32 Y = 0; Y < Height; ++Y)
        {
            for (int32 X = 0; X < Width; ++X)
            {
                FJ2KBlock& Block = Band.Blocks[(BlockY0 + Y) * Band.NumBlocksX + BlockX0 + X];

                // Inclusion in the first layer, from the root down
                bool bExcluded = false;
                for (int32 Node = NumLevels - 1; Node >= 0 && !bExcluded; --Node)
                {
                    bExcluded = Inclusion.Value(X, Y, Node) == 1;
                    if (!bExcluded && !Inclusion.WasReceived(X, Y, Node))
                    {
                        if (!Bits.ReadBit(Bit))
                        {
                            return false;
                        }

                        bExcluded = Bit == 0;
                        Inclusion.Value(X, Y, Node)       = static_cast<uint8>(1 - Bit);
                        Inclusion.WasReceived(X, Y, Node) = 1;
                    }
                }

                if (bExcluded)
                {
                    continue;
                }

                // Missing bit planes, each node's value counted on from its parent's
                uint32 Missing = 0;
                for (int32 Node = NumLevels; Node > 0; --Node)
                {
                    Missing = MissingMSBs.Value(X, Y, Node);
                    if (!MissingMSBs.WasReceived(X, Y, Node - 1))
                    {
                        for (Bit = 0; Bit == 0;)
                        {
                            if (!Bits.ReadBit(Bit))
                            {
                                return false;
                            }

                            Missing += 1 - Bit;
                        }

                        MissingMSBs.Value(X, Y, Node - 1)       = static_cast<uint8>(Missing);
                        MissingMSBs.WasReceived(X, Y, Node - 1) = 1;
                    }
                }

                if (Missing > Band.Kmax)
                {
                    return false;
                }

                // Passes: 1, 2, 3 to 5 in 2 bits, 6 to 36 in 5 and up to 164 in 7
                uint32 NumPasses = 1;
                uint32 Value     = 0;
                if (!Bits.ReadBit(Bit))
                {
                    return false;
                }

                if (Bit)
                {
                    NumPasses = 2;
                    if (!Bits.ReadBit(Bit))
                    {
                        return false;
                    }

                    if (Bit)
                    {
                        if (!Bits.ReadBits(2, Value))
                        {
                            return false;
                        }

                        NumPasses = 3 + Value;
                        if (Value == 3)
                        {
                            if (!Bits.ReadBits(5, Value))
                            {
                                return false;
                            }

                            NumPasses = 6 + Value;
                            if (Value == 31)
                            {
                                if (!Bits.ReadBits(7, Value))
                                {
                                    return false;
                                }

                                NumPasses = 37 + Value;
                            }
                        }
                    }
                }

                // Every 3 passes past the first set are placeholders, each a bit plane fewer to decode
                const uint32 Placeholders = (NumPasses - 1) / 3;
                Block.MissingMSBs = Missing + Placeholders;
                Block.NumPasses   = NumPasses - Placeholders * 3;

                int32 Lblock = 3;
                for (Bit = 1; Bit;)
                {
                    if (!Bits.ReadBit(Bit))
                    {
                        return false;
                    }

                    Lblock += static_cast<int32>(Bit);
                }

                if (!Bits.ReadBits(Lblock + 31 - std::countl_zero(Placeholders + 1), Value) || Value < 2 || Value >= 65535)
                {
                    return false;
                }

                Block.Lengths[0] = Value;
                Block.Lengths[1] = 0;
                if (Block.NumPasses > 1)
                {
                    if (!Bits.ReadBits(Lblock + (Block.NumPasses > 2 ? 1 : 0), Value) || Value >= 2047)
                    {
                        return false;
                    }

                    Block.Lengths[1] = Value;
                }
            }
        }
    }

    if (bFirst)
    {
        uint32 Bit = 0;
        Bits.ReadBit(Bit);
    }

    Bits.Terminate();
    if (Header.bEPH)
    {
        if (Cursor + 2 > Data.Size() || Data[static_cast<int32>(Cursor)] != (MarkerEPH >> 8) || Data[static_cast<int32>(Cursor + 1)] != (MarkerEPH & 0xFF))
        {
            return false;
        }

        Cursor += 2;
    }

    // The blocks' data follows in the same order
    for (FJ2KBand& Band : Resolution.Bands)
    {
        int32 BlockX0 = 0;
        int32 BlockY0 = 0;
        int32 BlockX1 = 0;
        int32 BlockY1 = 0;
        GetPrecinctBlocks(Resolution, Band, Level, PrecinctX, PrecinctY, BlockX0, BlockY0, BlockX1, BlockY1);
        for (int32 Y = BlockY0; !bEmpty && Y < BlockY1; ++Y)
        {
            for (int32 X = BlockX0; X < BlockX1; ++X)
            {
                FJ2KBlock&   Block = Band.Blocks[Y * Band.NumBlocksX + X];
                const uint64 Bytes = uint64(Block.Lengths[0]) + Block.Lengths[1];
                if (Block.NumPasses == 0 || Bytes == 0)
                {
                    continue;
                }

                if (Cursor + int64(Bytes) > Data.Size())
                {
                    return false;
                }

                Block.Data.Append(Data.Data() + Cursor, static_cast<int32>(Bytes));
                Cursor += static_cast<int64>(Bytes);
            }
        }
    }

    return true;
}

// The tile's packets in its progression order: LRCP and RLCP, the same with one layer, by resolution, component and precinct row by row;
// RPCL, PCRL and CPRL by where each precinct stands in the reference grid, its top left or the tile's corner when it starts before it, which is
// where the standard's position-driven loops reach it
static TArray<FJ2KPacket> OrderPackets(const FJ2KHeader& Header, const TArray<FJ2KTileComponent>& Components, int64 TileX0, int64 TileY0)
{
    TArray<FJ2KPacket> Packets;
    for (int32 Component = 0; Component < Components.Size(); ++Component)
    {
        const FJ2KComponentInfo& Info      = Header.Components[Component];
        const int32              NumLevels = Info.Coding.NumLevels;
        for (int32 Level = 0; Level < Components[Component].Resolutions.Size(); ++Level)
        {
            const FJ2KResolution& Resolution = Components[Component].Resolutions[Level];
            for (int32 Y = 0; Y < Resolution.NumPrecinctsY; ++Y)
            {
                for (int32 X = 0; X < Resolution.NumPrecinctsX; ++X)
                {
                    FJ2KPacket& Packet = Packets.Emplace();
                    Packet.Component  = Component;
                    Packet.Resolution = Level;
                    Packet.PrecinctX  = Resolution.FirstPrecinctX + X;
                    Packet.PrecinctY  = Resolution.FirstPrecinctY + Y;

                    const int64 PositionX = Math::Max(TileX0, (int64(Packet.PrecinctX) << (Resolution.PrecinctWidth + NumLevels - Level)) * Info.XR);
                    const int64 PositionY = Math::Max(TileY0, (int64(Packet.PrecinctY) << (Resolution.PrecinctHeight + NumLevels - Level)) * Info.YR);
                    const int64 Keys[5][4] =
                    {
                        { Level, Component, Y, X },
                        { Level, Component, Y, X },
                        { Level, PositionY, PositionX, Component },
                        { PositionY, PositionX, Component, Level },
                        { Component, PositionY, PositionX, Level },
                    };

                    Memory::Memcpy(Packet.Keys, Keys[Math::Min<int32>(Header.Progression, 4)], sizeof(Packet.Keys));
                }
            }
        }
    }

    Packets.SortWithPredicate([](const FJ2KPacket& Left, const FJ2KPacket& Right)
    {
        for (int32 Index = 0; Index < 4; ++Index)
        {
            if (Left.Keys[Index] != Right.Keys[Index])
            {
                return Left.Keys[Index] < Right.Keys[Index];
            }
        }

        return false;
    });

    return Packets;
}

// One 5/3 synthesis along a line, as OpenJPH's rev_horz_syn: the update step on the low-pass samples, then the predict step on the high-pass
// ones, each reaching past the ends by repeating the last sample, then the two interleaved. Even says whether the line starts low-pass
static void Synthesize53(const int64* Low, const int64* High, int32 Width, bool bEven, int64* Output)
{
    if (Width == 1)
    {
        Output[0] = bEven ? Low[0] : (High[0] >> 1);
        return;
    }

    const int32 NumLow  = (Width + (bEven ? 1 : 0)) >> 1;
    const int32 NumHigh = (Width + (bEven ? 0 : 1)) >> 1;

    // Each with a sample of room either side
    TArray<int64> Lows;
    TArray<int64> Highs;
    Lows.Resize(NumLow + 2);
    Highs.Resize(NumHigh + 2);
    Memory::Memcpy(Lows.Data() + 1, Low, NumLow * sizeof(int64));
    Memory::Memcpy(Highs.Data() + 1, High, NumHigh * sizeof(int64));

    int64* const L = Lows.Data() + 1;
    int64* const H = Highs.Data() + 1;

    H[-1]      = H[0];
    H[NumHigh] = H[NumHigh - 1];
    for (int32 Index = 0, Offset = bEven ? 0 : 1; Index < NumLow; ++Index)
    {
        L[Index] -= (2 + H[Index + Offset - 1] + H[Index + Offset]) >> 2;
    }

    L[-1]     = L[0];
    L[NumLow] = L[NumLow - 1];
    for (int32 Index = 0, Offset = bEven ? 1 : 0; Index < NumHigh; ++Index)
    {
        H[Index] += (L[Index + Offset - 1] + L[Index + Offset]) >> 1;
    }

    for (int32 Index = 0; Index < Width; ++Index)
    {
        const bool bLow = ((Index & 1) == 0) == bEven;
        Output[Index] = bLow ? L[Index >> 1] : H[Index >> 1];
    }
}

// The inverse 5/3 wavelet of a tile component, level by level: each resolution's rows from the one below and its HL, LH and HH, synthesized
// across, then its columns, as the standard's 2D_SR orders them
static void InverseWavelet(FJ2KTileComponent& Component, const TArray<TArray<int64>>& BandSamples, TArray<int64>& OutSamples)
{
    OutSamples = BandSamples[0];

    int32 Band = 1;
    for (int32 Level = 1; Level < Component.Resolutions.Size(); ++Level)
    {
        const FJ2KResolution& Resolution = Component.Resolutions[Level];
        const FJ2KResolution& Below      = Component.Resolutions[Level - 1];
        const int32           Width      = Resolution.X1 - Resolution.X0;
        const int32           Height     = Resolution.Y1 - Resolution.Y0;
        const int32           LowWidth   = Below.X1 - Below.X0;
        const TArray<int64>&  HL         = BandSamples[Band];
        const TArray<int64>&  LH         = BandSamples[Band + 1];
        const TArray<int64>&  HH         = BandSamples[Band + 2];
        const int32           HighWidth  = Resolution.Bands[0].X1 - Resolution.Bands[0].X0;
        Band += 3;

        if (Width <= 0 || Height <= 0)
        {
            OutSamples.Clear();
            continue;
        }

        // Rows: low rows from LL and HL, high rows from LH and HH
        const bool    bEvenX = (Resolution.X0 & 1) == 0;
        const bool    bEvenY = (Resolution.Y0 & 1) == 0;
        TArray<int64> Rows;
        Rows.Resize(Width * Height);
        int32 LowRow  = 0;
        int32 HighRow = 0;
        for (int32 Y = 0; Y < Height; ++Y)
        {
            const bool bLow = ((Y & 1) == 0) == bEvenY;
            if (bLow)
            {
                Synthesize53(OutSamples.Data() + LowRow * LowWidth, HL.Data() + LowRow * HighWidth, Width, bEvenX, Rows.Data() + Y * Width);
                ++LowRow;
            }
            else
            {
                Synthesize53(LH.Data() + HighRow * LowWidth, HH.Data() + HighRow * HighWidth, Width, bEvenX, Rows.Data() + Y * Width);
                ++HighRow;
            }
        }

        // Columns: the low rows and the high rows synthesized down
        OutSamples.Resize(Width * Height);
        TArray<int64> Lows;
        TArray<int64> Highs;
        TArray<int64> Column;
        Column.Resize(Height);
        for (int32 X = 0; X < Width; ++X)
        {
            Lows.Clear();
            Highs.Clear();
            for (int32 Y = 0; Y < Height; ++Y)
            {
                if (((Y & 1) == 0) == bEvenY)
                {
                    Lows.Add(Rows[Y * Width + X]);
                }
                else
                {
                    Highs.Add(Rows[Y * Width + X]);
                }
            }

            Synthesize53(Lows.Data(), Highs.Data(), Height, bEvenY, Column.Data());
            for (int32 Y = 0; Y < Height; ++Y)
            {
                OutSamples[Y * Width + X] = Column[Y];
            }
        }
    }
}

// Decodes a tile's code blocks and runs the inverse wavelet, writing each component's samples into its place in the image
static bool DecodeTile(const FJ2KHeader& Header, int64 TileX0, int64 TileY0, int64 TileX1, int64 TileY1, const TArray<uint8>& Data, TArray<FHTJ2KComponent>& OutComponents, FString& OutError)
{
    TArray<FJ2KTileComponent> Components;
    Components.Resize(Header.Components.Size());
    for (int32 Index = 0; Index < Components.Size(); ++Index)
    {
        BuildTileComponent(Header.Components[Index], TileX0, TileY0, TileX1, TileY1, Components[Index]);
    }

    int64 Cursor = 0;
    for (const FJ2KPacket& Packet : OrderPackets(Header, Components, TileX0, TileY0))
    {
        FJ2KResolution& Resolution = Components[Packet.Component].Resolutions[Packet.Resolution];
        if (!ReadPacket(Header, Resolution, Packet.Resolution, Packet.PrecinctX, Packet.PrecinctY, Data, Cursor))
        {
            OutError = FString::Printf(TEXT("the packet of component %d, resolution %d isn't valid"), Packet.Component, Packet.Resolution);
            return false;
        }
    }

    TArray<uint64> Decoded;
    for (int32 Index = 0; Index < Components.Size(); ++Index)
    {
        FJ2KTileComponent&       Component     = Components[Index];
        const FJ2KComponentInfo& Info          = Header.Components[Index];
        const bool               bStripeCausal = (Info.Coding.BlockStyle & StyleCausal) != 0;

        // Every band's samples, LL first, dequantized: the magnitude's bits above the reversible band's Kmax
        TArray<TArray<int64>> BandSamples;
        for (FJ2KResolution& Resolution : Component.Resolutions)
        {
            for (FJ2KBand& Band : Resolution.Bands)
            {
                if (Band.Kmax > 60)
                {
                    OutError = FString::Printf(TEXT("component %d has more bit planes than this decoder holds"), Index);
                    return false;
                }

                const int32     Width   = Band.X1 - Band.X0;
                TArray<int64>&  Samples = BandSamples.Emplace();
                Samples.Reset(Math::Max(Width * (Band.Y1 - Band.Y0), 0), 0);
                for (const FJ2KBlock& Block : Band.Blocks)
                {
                    const uint32 BlockWidth  = uint32(Block.X1 - Block.X0);
                    const uint32 BlockHeight = uint32(Block.Y1 - Block.Y0);
                    if (Block.NumPasses == 0 || Block.Data.IsEmpty() || BlockWidth == 0 || BlockHeight == 0)
                    {
                        continue;
                    }

                    // The decoder writes a line pair at a time, so an odd height takes a spare line
                    Decoded.Reset(static_cast<int32>(BlockWidth * (BlockHeight + 4)), 0ull);
                    if (!HTJ2KBlock::Decode(Block.Data.Data(), Block.MissingMSBs, Block.NumPasses, Block.Lengths[0], Block.Lengths[1], BlockWidth, BlockHeight, BlockWidth,
                        bStripeCausal, Decoded.Data()))
                    {
                        OutError = FString::Printf(TEXT("a code block of component %d can't be decoded"), Index);
                        return false;
                    }

                    const uint32 Shift = 63 - Band.Kmax;
                    for (uint32 Y = 0; Y < BlockHeight; ++Y)
                    {
                        for (uint32 X = 0; X < BlockWidth; ++X)
                        {
                            const uint64 Value     = Decoded[static_cast<int32>(Y * BlockWidth + X)];
                            const int64  Magnitude = static_cast<int64>((Value & 0x7FFFFFFFFFFFFFFFull) >> Shift);
                            Samples[(Block.Y0 - Band.Y0 + int32(Y)) * Width + Block.X0 - Band.X0 + int32(X)] = (Value >> 63) ? -Magnitude : Magnitude;
                        }
                    }
                }
            }
        }

        TArray<int64> Samples;
        InverseWavelet(Component, BandSamples, Samples);

        FHTJ2KComponent& Output = OutComponents[Index];
        const int32      Width  = Component.X1 - Component.X0;
        const int32      OffsetX = Component.X0 - static_cast<int32>(CeilDiv(Header.X0, Info.XR));
        const int32      OffsetY = Component.Y0 - static_cast<int32>(CeilDiv(Header.Y0, Info.YR));
        for (int32 Y = 0; Y < Component.Y1 - Component.Y0; ++Y)
        {
            Memory::Memcpy(Output.Samples.Data() + (OffsetY + Y) * Output.Width + OffsetX, Samples.Data() + Y * Width, Width * sizeof(int64));
        }
    }

    return true;
}

bool HTJ2K::Decode(const uint8* Data, uint64 Size, TArray<FHTJ2KComponent>& OutComponents, FString& OutError)
{
    OutComponents.Clear();

    FBinaryReader Reader(Data, Size);
    FJ2KHeader    Header;
    if (!ReadMainHeader(Reader, Header, OutError))
    {
        return false;
    }

    OutComponents.Resize(Header.Components.Size());
    for (int32 Index = 0; Index < Header.Components.Size(); ++Index)
    {
        const FJ2KComponentInfo& Info   = Header.Components[Index];
        FHTJ2KComponent&         Output = OutComponents[Index];
        Output.Width    = static_cast<int32>(CeilDiv(Header.Width, Info.XR) - CeilDiv(Header.X0, Info.XR));
        Output.Height   = static_cast<int32>(CeilDiv(Header.Height, Info.YR) - CeilDiv(Header.Y0, Info.YR));
        Output.BitDepth = Info.BitDepth;
        Output.bSigned  = Info.bSigned;
        if (int64(Output.Width) * Output.Height > int64(TNumericLimits<int32>::Max()))
        {
            OutError = FString(TEXT("a component holds more samples than fit"));
            return false;
        }

        Output.Samples.Reset(Output.Width * Output.Height, 0);
    }

    // Each tile's data from its tile parts in turn, as packets run on across them
    const int64 NumTilesX = CeilDiv(int64(Header.Width) - Header.TileX0, Header.TileWidth);
    const int64 NumTilesY = CeilDiv(int64(Header.Height) - Header.TileY0, Header.TileHeight);
    if (NumTilesX <= 0 || NumTilesY <= 0 || NumTilesX * NumTilesY > 65535)
    {
        OutError = FString(TEXT("its tiles aren't valid"));
        return false;
    }

    TArray<TArray<uint8>> TileData;
    TileData.Resize(static_cast<int32>(NumTilesX * NumTilesY));
    while (!Reader.HasError() && Reader.GetRemaining() >= 2)
    {
        const uint64 Start  = Reader.Tell();
        const uint16 Marker = Reader.ReadUInt16BE();
        if (Marker == MarkerEOC)
        {
            break;
        }

        const uint16 Length = Reader.ReadUInt16BE();
        const uint16 Tile   = Reader.ReadUInt16BE();
        const uint32 Bytes  = Reader.ReadUInt32BE();
        Reader.ReadUInt8();
        Reader.ReadUInt8();
        const uint64 End = Bytes == 0 ? Size - 2 : Start + Bytes;
        if (Marker != MarkerSOT || Length != 10 || Tile >= TileData.Size() || End > Size || End < Reader.Tell())
        {
            OutError = FString(TEXT("a tile part isn't valid"));
            return false;
        }

        // The tile part's header, up to SOD; packed packet headers aren't read, other markers are skipped
        while (!Reader.HasError() && Reader.Tell() < End)
        {
            const uint16 PartMarker = Reader.ReadUInt16BE();
            if (PartMarker == MarkerSOD)
            {
                break;
            }

            if (PartMarker == MarkerPPT || PartMarker == MarkerPOC || PartMarker == MarkerCOD || PartMarker == MarkerCOC || PartMarker == MarkerQCD || PartMarker == MarkerQCC ||
                PartMarker == MarkerRGN)
            {
                OutError = FString::Printf(TEXT("a tile part has marker 0x%04X, which this decoder doesn't read"), PartMarker);
                return false;
            }

            const uint16 PartLength = Reader.ReadUInt16BE();
            Reader.Seek(Reader.Tell() + PartLength - 2);
        }

        if (Reader.HasError() || Reader.Tell() > End)
        {
            OutError = FString(TEXT("a tile part's header isn't valid"));
            return false;
        }

        TileData[Tile].Append(Data + Reader.Tell(), static_cast<int32>(End - Reader.Tell()));
        Reader.Seek(End);
    }

    for (int32 Tile = 0; Tile < TileData.Size(); ++Tile)
    {
        const int64 TileX = Tile % NumTilesX;
        const int64 TileY = Tile / NumTilesX;
        const int64 X0    = Math::Max<int64>(Header.TileX0 + TileX * Header.TileWidth, Header.X0);
        const int64 Y0    = Math::Max<int64>(Header.TileY0 + TileY * Header.TileHeight, Header.Y0);
        const int64 X1    = Math::Min<int64>(Header.TileX0 + (TileX + 1) * Header.TileWidth, Header.Width);
        const int64 Y1    = Math::Min<int64>(Header.TileY0 + (TileY + 1) * Header.TileHeight, Header.Height);
        if (!DecodeTile(Header, X0, Y0, X1, Y1, TileData[Tile], OutComponents, OutError))
        {
            return false;
        }
    }

    // The reversible colour transform, then each component's level shift or nonlinearity, as OpenJPH's tile::pull
    const bool bSameSizes = OutComponents.Size() >= 3 && OutComponents[0].Samples.Size() == OutComponents[1].Samples.Size() && OutComponents[0].Samples.Size() == OutComponents[2].Samples.Size();
    if (Header.bColorTransform && bSameSizes)
    {
        for (int32 Index = 0; Index < OutComponents[0].Samples.Size(); ++Index)
        {
            const int64 Luma  = OutComponents[0].Samples[Index];
            const int64 Blue  = OutComponents[1].Samples[Index];
            const int64 Red   = OutComponents[2].Samples[Index];
            const int64 Green = Luma - ((Blue + Red) >> 2);
            OutComponents[0].Samples[Index] = Red + Green;
            OutComponents[1].Samples[Index] = Green;
            OutComponents[2].Samples[Index] = Blue + Green;
        }
    }

    for (int32 Index = 0; Index < OutComponents.Size(); ++Index)
    {
        FHTJ2KComponent& Component = OutComponents[Index];
        const int64      Half      = int64(1) << (Component.BitDepth - 1);
        const uint8      Type      = Header.Components[Index].Nonlinearity;
        for (int64& Sample : Component.Samples)
        {
            if (Type == NonlinearityComplement && Component.bSigned)
            {
                Sample = Sample >= 0 ? Sample : (-Sample - Half - 1);
            }
            else if (!Component.bSigned)
            {
                Sample += Half;
            }
        }
    }

    return true;
}
