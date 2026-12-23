#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "Core/Misc/BinaryReader.h"
#include "Core/Templates/NumericLimits.h"
#include "FormatOpenEXR/HTJ2K.h"
#include "FormatOpenEXR/HTJ2KInternal.h"

#include <bit>

// A JPEG 2000 (ITU-T T.800) codestream of HT code blocks (T.814): markers, the geometry of tiles, components, resolutions, subbands, precincts
// and code blocks, packet headers, dequantization, the 5/3 and 9/7 wavelets, the colour transforms and the nonlinearities. The geometry and packet order
// follow the standard; the packet headers, lifting and conversions follow OpenJPH (BSD-2-Clause, Copyright Aous Naman, Kakadu Software and the
// University of New South Wales, see LICENSE-OpenJPH.md), with which OpenEXR writes these codestreams

static constexpr uint16 MARKER_SOC = 0xFF4F;
static constexpr uint16 MARKER_CAP = 0xFF50;
static constexpr uint16 MARKER_SIZ = 0xFF51;
static constexpr uint16 MARKER_COD = 0xFF52;
static constexpr uint16 MARKER_COC = 0xFF53;
static constexpr uint16 MARKER_QCD = 0xFF5C;
static constexpr uint16 MARKER_QCC = 0xFF5D;
static constexpr uint16 MARKER_RGN = 0xFF5E;
static constexpr uint16 MARKER_POC = 0xFF5F;
static constexpr uint16 MARKER_PPM = 0xFF60;
static constexpr uint16 MARKER_PPT = 0xFF61;
static constexpr uint16 MARKER_NLT = 0xFF76;
static constexpr uint16 MARKER_SOT = 0xFF90;
static constexpr uint16 MARKER_SOP = 0xFF91;
static constexpr uint16 MARKER_EPH = 0xFF92;
static constexpr uint16 MARKER_SOD = 0xFF93;
static constexpr uint16 MARKER_EOC = 0xFFD9;

// Part 2's markers, for extensions this decoder doesn't read
static constexpr uint16 FIRST_PART2_MARKER = 0xFF70;
static constexpr uint16 LAST_PART2_MARKER  = 0xFF7F;

// Code block styles: vertically causal context, HT blocks, and HT mixed with Part 1 ones
static constexpr uint8 STYLE_CAUSAL = 0x08;
static constexpr uint8 STYLE_HT     = 0x40;
static constexpr uint8 STYLE_MIXED  = 0x80;

// The nonlinearities: none; a lookup table; the binary complement, which codes negative integers' magnitudes the way positive ones are; and
// the binary complement after a lookup table
static constexpr uint8 NONLINEARITY_NONE          = 0;
static constexpr uint8 NONLINEARITY_TABLE         = 2;
static constexpr uint8 NONLINEARITY_COMPLEMENT    = 3;
static constexpr uint8 NONLINEARITY_COMPLEMENT_TABLE = 4;

// The 9/7 wavelet's lifting steps in synthesis order and its scaling, and the irreversible colour transform's weights, as OpenJPH has them
static constexpr float LIFTING_STEPS97[4] = { 0.443506852043971f, 0.882911075530934f, -0.052980118572961f, -1.586134342059924f };
static constexpr float SCALING97          = 1.230174104914001f;
static constexpr float RED_WEIGHT         = 0.299f;
static constexpr float GREEN_WEIGHT       = 0.587f;
static constexpr float BLUE_WEIGHT        = 0.114f;

static constexpr uint16 ALL_COMPONENTS = 0xFFFF;
static constexpr int32  MAX_LEVELS     = 32;
static constexpr int64  MAX_TILES      = 65535;

struct FJ2KCoding
{
    uint8 NumLevels   = 5;
    uint8 BlockWidth  = 6;
    uint8 BlockHeight = 6;
    uint8 BlockStyle  = 0;

    /** @brief 0 for the irreversible 9/7 wavelet and 1 for the reversible 5/3; higher ones are Part 2 kernels from ATK markers */
    uint8 Wavelet     = 1;
    bool  bReversible = true;

    /** @brief Each resolution's precinct size as a power of 2 */
    uint8 PrecinctWidths[MAX_LEVELS + 1];
    uint8 PrecinctHeights[MAX_LEVELS + 1];
};

struct FJ2KQuantization
{
    /** @brief 0 for none, 1 for derived and 2 for expounded step sizes */
    uint8 Style     = 0;
    uint8 GuardBits = 1;

    /** @brief Per subband in order, LL then each resolution's HL, LH and HH: an exponent << 3 without quantization, epsilon << 11 | mu with */
    TArray<uint16> Steps;
};

// A nonlinearity and, for the lookup table types, the table OpenJPH's nlt_rec::prepare_for_decoding makes: points on [0, 1] spaced evenly
// between Min and Max, with a point of room either side
struct FJ2KNonlinearity
{
    uint8         Type     = NONLINEARITY_NONE;
    int32         BitDepth = 0;
    bool          bSigned  = false;
    float         Min      = 0.0f;
    float         Max      = 0.0f;
    float         Delta    = 0.0f;
    float         InvDelta = 0.0f;
    float         Scale    = 0.0f;
    TArray<float> Points;
};

struct FJ2KComponentInfo
{
    uint8            BitDepth = 8;
    bool             bSigned  = false;
    uint8            XR       = 1;
    uint8            YR       = 1;
    FJ2KCoding       Coding;
    FJ2KQuantization Quantization;
    FJ2KNonlinearity Nonlinearity;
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

    /** @brief The COD's coding style, which components without their own COC take */
    FJ2KCoding Coding;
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

    /** @brief For the irreversible wavelet, the quantization step a decoded magnitude, 31 bits from the top, is multiplied by */
    float             Step = 0.0f;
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
    OutCoding.Wavelet     = Reader.ReadUInt8();
    OutCoding.bReversible = OutCoding.Wavelet == 1;
    for (int32 Level = 0; Level <= MAX_LEVELS; ++Level)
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

// An NLT marker after its component index: the bit depth, the type and, for a table, its points from Min to Max, each PointBits wide, as
// fractions of [0, 1] they're stored as
static bool ReadNonlinearity(FBinaryReader& Reader, FJ2KNonlinearity& OutNonlinearity)
{
    const uint8 Depth = Reader.ReadUInt8();
    OutNonlinearity.Type     = Reader.ReadUInt8();
    OutNonlinearity.BitDepth = (Depth & 0x7F) + 1;
    OutNonlinearity.bSigned  = (Depth & 0x80) != 0;
    if (OutNonlinearity.Type == NONLINEARITY_NONE || OutNonlinearity.Type == NONLINEARITY_COMPLEMENT)
    {
        return !Reader.HasError();
    }

    if (OutNonlinearity.Type != NONLINEARITY_TABLE && OutNonlinearity.Type != NONLINEARITY_COMPLEMENT_TABLE)
    {
        return false;
    }

    const int32  NumPoints = Reader.ReadUInt16BE() + 1;
    const uint32 Min       = Reader.ReadUInt32BE();
    const uint32 Max       = Reader.ReadUInt32BE();
    const uint8  PointBits = Reader.ReadUInt8();
    if (Reader.HasError() || NumPoints < 2 || NumPoints > 8192 || Min >= Max || PointBits == 0 || PointBits > 32 || OutNonlinearity.BitDepth > 32)
    {
        return false;
    }

    const double ToUnit  = 1.0 / double((1ull << 32) - 1);
    const float  Divider = static_cast<float>(1.0 / double(1ull << OutNonlinearity.BitDepth));
    OutNonlinearity.Min      = static_cast<float>(double(Min) * ToUnit);
    OutNonlinearity.Max      = static_cast<float>(double(Max) * ToUnit);

    // Two that differ can still be the same float
    if (OutNonlinearity.Max <= OutNonlinearity.Min)
    {
        return false;
    }

    OutNonlinearity.Delta    = (OutNonlinearity.Max - OutNonlinearity.Min) / float(NumPoints - 1);
    OutNonlinearity.InvDelta = float(NumPoints - 1) / (OutNonlinearity.Max - OutNonlinearity.Min);
    OutNonlinearity.Scale    = float(1ull << OutNonlinearity.BitDepth);

    OutNonlinearity.Points.Resize(NumPoints + 2);
    for (int32 Point = 0; Point < NumPoints; ++Point)
    {
        const uint32 Value = PointBits <= 8 ? Reader.ReadUInt8() : (PointBits <= 16 ? Reader.ReadUInt16BE() : Reader.ReadUInt32BE());
        OutNonlinearity.Points[Point + 1] = PointBits <= 16 ? float(int32(Value)) * Divider : float(Value) * Divider;
    }

    OutNonlinearity.Points[0]             = OutNonlinearity.Points[1];
    OutNonlinearity.Points[NumPoints + 1] = OutNonlinearity.Points[NumPoints];
    return !Reader.HasError();
}

// The main header's markers, leaving the reader at the first tile part
static bool ReadMainHeader(FBinaryReader& Reader, FJ2KHeader& OutHeader, FString& OutError)
{
    if (Reader.ReadUInt16BE() != MARKER_SOC)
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
        if (Marker == MARKER_SOT)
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
        if (Marker == MARKER_SIZ)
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
        else if (Marker == MARKER_COD)
        {
            const uint8 Style = Reader.ReadUInt8();
            OutHeader.Progression     = Reader.ReadUInt8();
            const uint16 Layers       = Reader.ReadUInt16BE();
            OutHeader.bColorTransform = Reader.ReadUInt8() != 0;
            OutHeader.bSOP            = (Style & 0x2) != 0;
            OutHeader.bEPH            = (Style & 0x4) != 0;

            ReadCodingStyle(Reader, (Style & 0x1) != 0, OutHeader.Coding);
            for (int32 Index = 0; Index < NumComponents; ++Index)
            {
                OutHeader.Components[Index].Coding = bComponentCoding[Index] ? OutHeader.Components[Index].Coding : OutHeader.Coding;
            }

            if (Layers != 1)
            {
                OutError = FString::Printf(TEXT("it has %u quality layers, where this decoder reads one"), Layers);
                return false;
            }

            bCoding = true;
        }
        else if (Marker == MARKER_COC)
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
        else if (Marker == MARKER_QCD)
        {
            FJ2KQuantization Quantization;
            ReadQuantization(Reader, End, Quantization);
            for (int32 Index = 0; Index < NumComponents; ++Index)
            {
                OutHeader.Components[Index].Quantization = bComponentSteps[Index] ? OutHeader.Components[Index].Quantization : Quantization;
            }

            bSteps = true;
        }
        else if (Marker == MARKER_QCC)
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
        else if (Marker == MARKER_NLT)
        {
            const uint16 Index = Reader.ReadUInt16BE();
            FJ2KNonlinearity Nonlinearity;
            if (!ReadNonlinearity(Reader, Nonlinearity))
            {
                OutError = FString(TEXT("its NLT marker isn't valid, or uses a nonlinearity this decoder doesn't read"));
                return false;
            }

            for (int32 Component = 0; Component < NumComponents; ++Component)
            {
                // A component's own NLT outranks the one for all
                if ((Index == ALL_COMPONENTS && Nonlinearities[Component] < 0) || Index == Component)
                {
                    OutHeader.Components[Component].Nonlinearity = Nonlinearity;
                    Nonlinearities[Component] = Index == ALL_COMPONENTS ? -1 : Component;
                }
            }
        }
        else if (Marker == MARKER_POC || Marker == MARKER_RGN || Marker == MARKER_PPM || (Marker >= FIRST_PART2_MARKER && Marker <= LAST_PART2_MARKER))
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

    // The first tile holds the image area's first sample, by the standard's B.3
    if (OutHeader.TileX0 > OutHeader.X0 || OutHeader.TileY0 > OutHeader.Y0 || uint64(OutHeader.TileX0) + OutHeader.TileWidth <= OutHeader.X0 ||
        uint64(OutHeader.TileY0) + OutHeader.TileHeight <= OutHeader.Y0)
    {
        OutError = FString(TEXT("its tiles don't start at its image area"));
        return false;
    }

    for (const FJ2KComponentInfo& Component : OutHeader.Components)
    {
        const uint8 Style = Component.Coding.BlockStyle;
        if (Component.XR == 0 || Component.YR == 0 || Component.Coding.NumLevels > MAX_LEVELS || Component.Coding.BlockWidth + Component.Coding.BlockHeight > 12 ||
            Component.Coding.BlockWidth > 10 || Component.Coding.BlockHeight > 10 || Component.BitDepth > 38)
        {
            OutError = FString(TEXT("a component's coding parameters aren't valid"));
            return false;
        }

        if ((Style & STYLE_HT) == 0 || (Style & STYLE_MIXED) != 0)
        {
            OutError = FString(TEXT("it has JPEG 2000 Part 1 code blocks, where this decoder reads HT ones"));
            return false;
        }

        if (Component.Coding.Wavelet > 1)
        {
            OutError = FString::Printf(TEXT("a component uses Part 2 wavelet kernel %d, where this decoder reads the 9/7 and 5/3 ones"), Component.Coding.Wavelet);
            return false;
        }

        // An irreversible sample is rounded to an integer of the component's depth in 32 bits, as OpenJPH holds it
        if (!Component.Coding.bReversible && (Component.Quantization.Style == 0 || Component.BitDepth > 32))
        {
            OutError = FString(TEXT("a component uses the irreversible wavelet without quantization steps, or deeper than 32 bits"));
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

            // Without quantization the exponent gives the magnitude's bits, with it the step's epsilon; derived steps take the LL band's,
            // its epsilon lowered by the levels between, as the standard's E.1.1.2 has it
            const FJ2KQuantization& Quantization = Info.Quantization;
            const int32             StepIndex    = Quantization.Style == 1 ? 0 : (Level == 0 ? 0 : (Level - 1) * 3 + Type);
            const uint16            Step         = Quantization.Steps.IsEmpty() ? 0 : Quantization.Steps[Math::Min(StepIndex, Quantization.Steps.Size() - 1)];
            const int32             Epsilon      = Quantization.Style == 0 ? (Step >> 3) : (Step >> 11) - (Quantization.Style == 1 ? NumLevels - BandDown : 0);
            Band.Kmax = uint32(Epsilon <= 0 ? 0 : Epsilon - 1) + Quantization.GuardBits;

            // OpenJPH's param_qcd::get_irrev_delta: the mantissa times the band's gain over 2^11 and 2^epsilon, then scaled to a magnitude whose
            // top bit is bit 31 minus Kmax
            if (!Coding.bReversible && Band.Kmax <= 30)
            {
                static constexpr float Gains[4] = { 1.0f, 2.0f, 2.0f, 4.0f };
                float Mantissa = float((Step & 0x7FF) | 0x800) * Gains[Type];
                Mantissa  /= float(1 << 11);
                Mantissa  /= float(1u << Math::Max(Epsilon, 0));
                Band.Step  = Mantissa / float(1u << (31 - Band.Kmax));
            }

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
    if (Header.bSOP && Cursor + 6 <= Data.Size() && Data[static_cast<int32>(Cursor)] == (MARKER_SOP >> 8) && Data[static_cast<int32>(Cursor + 1)] == (MARKER_SOP & 0xFF))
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
        if (Cursor + 2 > Data.Size() || Data[static_cast<int32>(Cursor)] != (MARKER_EPH >> 8) || Data[static_cast<int32>(Cursor + 1)] != (MARKER_EPH & 0xFF))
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
static void Synthesize(const int64* Low, const int64* High, int32 Width, bool bEven, int64* Output)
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

// Each step rounds as OpenJPH's do, so the 9/7 wavelet and the conversions after it keep the order of their float operations
DISABLE_FAST_FLOAT_MATH

// One 9/7 synthesis along a line, as OpenJPH's irv_horz_syn: the low-pass samples scaled by K and the high-pass by 1/K, then the four lifting
// steps, each on the samples the one before didn't change, then the two interleaved
static void Synthesize(const float* Low, const float* High, int32 Width, bool bEven, float* Output)
{
    if (Width == 1)
    {
        Output[0] = bEven ? Low[0] : High[0] * 0.5f;
        return;
    }

    const int32 NumLow  = (Width + (bEven ? 1 : 0)) >> 1;
    const int32 NumHigh = (Width + (bEven ? 0 : 1)) >> 1;

    TArray<float> Lows;
    TArray<float> Highs;
    Lows.Resize(NumLow + 2);
    Highs.Resize(NumHigh + 2);

    const float InverseScaling = 1.0f / SCALING97;
    for (int32 Index = 0; Index < NumLow; ++Index)
    {
        Lows[Index + 1] = Low[Index] * SCALING97;
    }

    for (int32 Index = 0; Index < NumHigh; ++Index)
    {
        Highs[Index + 1] = High[Index] * InverseScaling;
    }

    float* Changed      = Lows.Data() + 1;
    float* Other        = Highs.Data() + 1;
    int32  NumChanged   = NumLow;
    int32  NumOther     = NumHigh;
    bool   bChangedEven = bEven;
    for (float Step : LIFTING_STEPS97)
    {
        Other[-1]       = Other[0];
        Other[NumOther] = Other[NumOther - 1];

        const int32 Offset = bChangedEven ? 0 : 1;
        for (int32 Index = 0; Index < NumChanged; ++Index)
        {
            Changed[Index] -= Step * (Other[Index + Offset - 1] + Other[Index + Offset]);
        }

        float* const Swap = Changed;
        Changed      = Other;
        Other        = Swap;
        bChangedEven = !bChangedEven;
        const int32 Count = NumChanged;
        NumChanged = NumOther;
        NumOther   = Count;
    }

    const float* const L = Lows.Data() + 1;
    const float* const H = Highs.Data() + 1;
    for (int32 Index = 0; Index < Width; ++Index)
    {
        const bool bLow = ((Index & 1) == 0) == bEven;
        Output[Index] = bLow ? L[Index >> 1] : H[Index >> 1];
    }
}

// OpenJPH's rounding on x86, _mm_cvtps_epi32 under round to nearest, which every x86-64 build takes: halves to even, and NaN or anything
// outside an int32 to INT_MIN. Its generic path, which ARM builds take, rounds halves away from zero instead
static int32 RoundToInteger(float Value)
{
    if (!(Value >= -2147483648.0f && Value < 2147483648.0f))
    {
        return TNumericLimits<int32>::Min();
    }

    const float Floor    = Math::Floor(Value);
    const float Fraction = Value - Floor;
    int64       Integer  = static_cast<int64>(Floor);
    if (Fraction > 0.5f || (Fraction == 0.5f && (Integer & 1) != 0))
    {
        ++Integer;
    }

    return static_cast<int32>(Integer);
}

// An irreversible sample to an integer of the component's depth, as OpenJPH's irv_convert_to_integer: scaled up, rounded and limited to the
// depth's range, then for a signed component the binary complement, or for an unsigned one the level shift
static int64 ConvertToInteger(float Value, int32 BitDepth, bool bSigned, bool bComplement)
{
    const int32 Lowest  = TNumericLimits<int32>::Min() >> (32 - BitDepth);
    const int32 Highest = TNumericLimits<int32>::Max() >> (32 - BitDepth);
    const float Scaled  = Value * float(1ull << BitDepth);

    int32 Integer = RoundToInteger(Scaled);
    Integer = Scaled >= float(Lowest) ? Integer : Lowest;
    Integer = Scaled < -float(Lowest) ? Integer : Highest;

    if (!bSigned)
    {
        return int64(Integer) + (int64(1) << (BitDepth - 1));
    }

    const uint32 Bias = static_cast<uint32>(1ull << (BitDepth - 1)) + 1u;
    return bComplement && Integer < 0 ? int64(static_cast<int32>(0u - static_cast<uint32>(Integer) - Bias)) : int64(Integer);
}

// Through a nonlinearity's table, as OpenJPH's irv_convert_to_integer_nlt: the sample moved to [0, 1], interpolated between the table's points
// and scaled to the table's depth, then for type 4 the binary complement
static int64 ConvertThroughTable(float Value, const FJ2KNonlinearity& Table)
{
    float Unit = Value + 0.5f;
    Unit = Math::Max(Unit, Table.Min);
    Unit = Math::Min(Unit, Table.Max);

    const float* const Points = Table.Points.Data() + 1;
    const uint32       Index  = static_cast<uint32>(Math::Floor((Unit - Table.Min) * Table.InvDelta));
    const float        Start  = Table.Min + float(Index) * Table.Delta;
    const float        Low    = Points[Index];
    const float        High   = Points[Index + 1];
    const float        Mapped = Low + (Unit - Start) * Table.InvDelta * (High - Low);

    if (!Table.bSigned)
    {
        return RoundToInteger(Mapped * Table.Scale);
    }

    const float  Half    = float(1ull << (Table.BitDepth - 1));
    const uint32 Bias    = static_cast<uint32>(1ull << (Table.BitDepth - 1)) + 1u;
    const int32  Integer = RoundToInteger(Mapped * Table.Scale - Half);
    return Table.Type == NONLINEARITY_COMPLEMENT_TABLE && Integer < 0 ? int64(static_cast<int32>(0u - static_cast<uint32>(Integer) - Bias)) : int64(Integer);
}

// The inverse irreversible colour transform of one sample, Y, Cb and Cr to red, green and blue in place, as OpenJPH's ict_backward
static void InverseICT(float& InOutY, float& InOutCb, float& InOutCr)
{
    static const float RedFromCr   = float(2.0 * (1.0 - double(RED_WEIGHT)));
    static const float BlueFromCb  = float(2.0 * (1.0 - double(BLUE_WEIGHT)));
    static const float GreenFromCr = float(2.0 * double(RED_WEIGHT) * (1.0 - double(RED_WEIGHT)) / double(GREEN_WEIGHT));
    static const float GreenFromCb = float(2.0 * double(BLUE_WEIGHT) * (1.0 - double(BLUE_WEIGHT)) / double(GREEN_WEIGHT));

    const float Y  = InOutY;
    const float Cb = InOutCb;
    const float Cr = InOutCr;
    InOutY  = Y + RedFromCr * Cr;
    InOutCb = Y - GreenFromCr * Cr - GreenFromCb * Cb;
    InOutCr = Y + BlueFromCb * Cb;
}

ENABLE_FAST_FLOAT_MATH

// The inverse wavelet of a tile component, level by level: each resolution's rows from the one below and its HL, LH and HH, synthesized
// across, then its columns, as the standard's 2D_SR orders them; integers take the 5/3 wavelet and floats the 9/7
template<typename SampleType>
static void InverseWavelet(const FJ2KTileComponent& Component, const TArray<TArray<SampleType>>& BandSamples, TArray<SampleType>& OutSamples)
{
    OutSamples = BandSamples[0];

    int32 Band = 1;
    for (int32 Level = 1; Level < Component.Resolutions.Size(); ++Level)
    {
        const FJ2KResolution&      Resolution = Component.Resolutions[Level];
        const FJ2KResolution&      Below      = Component.Resolutions[Level - 1];
        const int32                Width      = Resolution.X1 - Resolution.X0;
        const int32                Height     = Resolution.Y1 - Resolution.Y0;
        const int32                LowWidth   = Below.X1 - Below.X0;
        const int32                HighWidth  = Resolution.Bands[0].X1 - Resolution.Bands[0].X0;
        const TArray<SampleType>&  HL         = BandSamples[Band];
        const TArray<SampleType>&  LH         = BandSamples[Band + 1];
        const TArray<SampleType>&  HH         = BandSamples[Band + 2];
        Band += 3;

        if (Width <= 0 || Height <= 0)
        {
            OutSamples.Clear();
            continue;
        }

        // Rows: low rows from LL and HL, high rows from LH and HH
        const bool         bEvenX = (Resolution.X0 & 1) == 0;
        const bool         bEvenY = (Resolution.Y0 & 1) == 0;
        TArray<SampleType> Rows;
        Rows.Resize(Width * Height);
        int32 LowRow  = 0;
        int32 HighRow = 0;
        for (int32 Y = 0; Y < Height; ++Y)
        {
            if (((Y & 1) == 0) == bEvenY)
            {
                Synthesize(OutSamples.Data() + LowRow * LowWidth, HL.Data() + LowRow * HighWidth, Width, bEvenX, Rows.Data() + Y * Width);
                ++LowRow;
            }
            else
            {
                Synthesize(LH.Data() + HighRow * LowWidth, HH.Data() + HighRow * HighWidth, Width, bEvenX, Rows.Data() + Y * Width);
                ++HighRow;
            }
        }

        // Columns: the low rows and the high rows synthesized down
        OutSamples.Resize(Width * Height);
        TArray<SampleType> Lows;
        TArray<SampleType> Highs;
        TArray<SampleType> Column;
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

            Synthesize(Lows.Data(), Highs.Data(), Height, bEvenY, Column.Data());
            for (int32 Y = 0; Y < Height; ++Y)
            {
                OutSamples[Y * Width + X] = Column[Y];
            }
        }
    }
}

// Copies a tile component's samples into its place in the component's whole image
template<typename SampleType>
static void PlaceTileComponent(const FJ2KTileComponent& Component, int32 ImageX0, int32 ImageY0, int32 ImageWidth, const TArray<SampleType>& Samples, SampleType* Image)
{
    const int32 Width = Component.X1 - Component.X0;
    for (int32 Y = 0; Y < Component.Y1 - Component.Y0; ++Y)
    {
        Memory::Memcpy(Image + int64(Component.Y0 - ImageY0 + Y) * ImageWidth + (Component.X0 - ImageX0), Samples.Data() + int64(Y) * Width, Width * sizeof(SampleType));
    }
}

// Zeros for a component, false when there isn't memory for them
template<typename SampleType>
static bool AllocateSamples(const FHTJ2KComponent& Component, TArray<SampleType>& OutSamples)
{
    if (!OutSamples.TryResizeUninitialized(Component.Width * Component.Height))
    {
        return false;
    }

    OutSamples.Fill(SampleType(0));
    return true;
}

// Decodes a tile's code blocks and runs the inverse wavelet, writing each component's samples into its place in the image: reversible ones
// as integers, irreversible ones as floats in OutFloats
static bool DecodeTile(const FJ2KHeader& Header, int64 TileX0, int64 TileY0, int64 TileX1, int64 TileY1, const TArray<uint8>& Data, TArray<FHTJ2KComponent>& OutComponents,
    TArray<TArray<float>>& OutFloats, FString& OutError)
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
    TArray<uint64> Raw;
    for (int32 Index = 0; Index < Components.Size(); ++Index)
    {
        FJ2KTileComponent&       Component     = Components[Index];
        const FJ2KComponentInfo& Info          = Header.Components[Index];
        const bool               bReversible   = Info.Coding.bReversible;
        const bool               bStripeCausal = (Info.Coding.BlockStyle & STYLE_CAUSAL) != 0;

        // Every band's samples, LL first, dequantized: a reversible band's magnitude bits above its Kmax, an irreversible one's 31 bits from the
        // top times its step, as OpenJPH's 32-bit blocks hold them
        TArray<TArray<int64>> Integers;
        TArray<TArray<float>> Floats;
        for (FJ2KResolution& Resolution : Component.Resolutions)
        {
            for (FJ2KBand& Band : Resolution.Bands)
            {
                if (Band.Kmax > (bReversible ? 60u : 30u))
                {
                    OutError = FString::Printf(TEXT("component %d has more bit planes than this decoder holds"), Index);
                    return false;
                }

                const int32 Width = Band.X1 - Band.X0;
                Raw.Reset(Math::Max(Width * (Band.Y1 - Band.Y0), 0), 0ull);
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

                    for (uint32 Y = 0; Y < BlockHeight; ++Y)
                    {
                        Memory::Memcpy(Raw.Data() + (Block.Y0 - Band.Y0 + int32(Y)) * Width + Block.X0 - Band.X0, Decoded.Data() + Y * BlockWidth, BlockWidth * sizeof(uint64));
                    }
                }

                if (bReversible)
                {
                    TArray<int64>& BandIntegers = Integers.Emplace();
                    BandIntegers.Resize(Raw.Size());
                    for (int32 Sample = 0; Sample < Raw.Size(); ++Sample)
                    {
                        const int64 Magnitude = static_cast<int64>((Raw[Sample] & 0x7FFFFFFFFFFFFFFFull) >> (63 - Band.Kmax));
                        BandIntegers[Sample] = (Raw[Sample] >> 63) ? -Magnitude : Magnitude;
                    }
                }
                else
                {
                    TArray<float>& BandFloats = Floats.Emplace();
                    BandFloats.Resize(Raw.Size());
                    for (int32 Sample = 0; Sample < Raw.Size(); ++Sample)
                    {
                        const uint32 Value = static_cast<uint32>(Raw[Sample] >> 32);
                        const float  Level = float(Value & 0x7FFFFFFFu) * Band.Step;
                        BandFloats[Sample] = (Value & 0x80000000u) ? -Level : Level;
                    }
                }
            }
        }

        FHTJ2KComponent& Output  = OutComponents[Index];
        const int32      ImageX0 = static_cast<int32>(CeilDiv(Header.X0, Info.XR));
        const int32      ImageY0 = static_cast<int32>(CeilDiv(Header.Y0, Info.YR));
        if (bReversible)
        {
            TArray<int64> Samples;
            InverseWavelet(Component, Integers, Samples);
            PlaceTileComponent(Component, ImageX0, ImageY0, Output.Width, Samples, Output.Samples.Data());
        }
        else
        {
            TArray<float> Samples;
            InverseWavelet(Component, Floats, Samples);
            PlaceTileComponent(Component, ImageX0, ImageY0, Output.Width, Samples, OutFloats[Index].Data());
        }
    }

    return true;
}

bool HTJ2K::Decode(const uint8* Data, uint64 Size, const FHTJ2KLimits& Limits, FHTJ2KImage& OutImage, FString& OutError)
{
    OutImage = FHTJ2KImage();

    FBinaryReader Reader(Data, Size);
    FJ2KHeader    Header;
    if (!ReadMainHeader(Reader, Header, OutError))
    {
        return false;
    }

    const int64 Width  = int64(Header.Width) - Header.X0;
    const int64 Height = int64(Header.Height) - Header.Y0;
    if (Header.Components.Size() != Limits.NumComponents || Width > Limits.MaxWidth || Height > Limits.MaxHeight ||
        Header.Width > uint32(TNumericLimits<int32>::Max()) || Header.Height > uint32(TNumericLimits<int32>::Max()))
    {
        OutError = FString::Printf(TEXT("it holds %d components of %lld x %lld, not %d of at most %lld x %lld"), Header.Components.Size(), Width, Height,
            Limits.NumComponents, Limits.MaxWidth, Limits.MaxHeight);
        return false;
    }

    OutImage.Width       = static_cast<int32>(Header.Width - Header.X0);
    OutImage.Height      = static_cast<int32>(Header.Height - Header.Y0);
    OutImage.bReversible = Header.Coding.bReversible;
    OutImage.NumLevels   = Header.Coding.NumLevels;

    TArray<FHTJ2KComponent>& OutComponents = OutImage.Components;

    TArray<TArray<float>> Floats;
    Floats.Resize(Header.Components.Size());
    OutComponents.Resize(Header.Components.Size());
    for (int32 Index = 0; Index < Header.Components.Size(); ++Index)
    {
        const FJ2KComponentInfo& Info   = Header.Components[Index];
        FHTJ2KComponent&         Output = OutComponents[Index];
        Output.Width    = static_cast<int32>(CeilDiv(Header.Width, Info.XR) - CeilDiv(Header.X0, Info.XR));
        Output.Height   = static_cast<int32>(CeilDiv(Header.Height, Info.YR) - CeilDiv(Header.Y0, Info.YR));
        Output.XSampling   = Info.XR;
        Output.YSampling   = Info.YR;
        Output.BitDepth    = Info.BitDepth;
        Output.bSigned     = Info.bSigned;
        Output.bReversible = Info.Coding.bReversible;
        if (int64(Output.Width) * Output.Height > int64(TNumericLimits<int32>::Max()))
        {
            OutError = FString(TEXT("a component holds more samples than fit"));
            return false;
        }

        if (!AllocateSamples(Output, Output.Samples) || (!Info.Coding.bReversible && !AllocateSamples(Output, Floats[Index])))
        {
            OutError = FString::Printf(TEXT("there isn't memory for a component's %d x %d samples"), Output.Width, Output.Height);
            return false;
        }
    }

    // Each tile's data from its tile parts in turn, as packets run on across them
    const int64 NumTilesX = CeilDiv(int64(Header.Width) - Header.TileX0, Header.TileWidth);
    const int64 NumTilesY = CeilDiv(int64(Header.Height) - Header.TileY0, Header.TileHeight);
    if (NumTilesX > MAX_TILES || NumTilesY > MAX_TILES || NumTilesX * NumTilesY > MAX_TILES)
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
        if (Marker == MARKER_EOC)
        {
            break;
        }

        const uint16 Length = Reader.ReadUInt16BE();
        const uint16 Tile   = Reader.ReadUInt16BE();
        const uint32 Bytes  = Reader.ReadUInt32BE();
        Reader.ReadUInt8();
        Reader.ReadUInt8();
        const uint64 End = Bytes == 0 ? Size - 2 : Start + Bytes;
        if (Marker != MARKER_SOT || Length != 10 || Tile >= TileData.Size() || End > Size || End < Reader.Tell())
        {
            OutError = FString(TEXT("a tile part isn't valid"));
            return false;
        }

        // The tile part's header, up to SOD; packed packet headers aren't read, other markers are skipped
        while (!Reader.HasError() && Reader.Tell() < End)
        {
            const uint16 PartMarker = Reader.ReadUInt16BE();
            if (PartMarker == MARKER_SOD)
            {
                break;
            }

            if (PartMarker == MARKER_PPT || PartMarker == MARKER_POC || PartMarker == MARKER_COD || PartMarker == MARKER_COC || PartMarker == MARKER_QCD || PartMarker == MARKER_QCC ||
                PartMarker == MARKER_RGN)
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
        if (!DecodeTile(Header, X0, Y0, X1, Y1, TileData[Tile], OutComponents, Floats, OutError))
        {
            return false;
        }
    }

    // The colour transform of the first three components, reversible or irreversible as their wavelet is, then each component's level shift
    // or nonlinearity, as OpenJPH's tile::pull
    const bool bSameSizes = OutComponents.Size() >= 3 && OutComponents[0].Samples.Size() == OutComponents[1].Samples.Size() && OutComponents[0].Samples.Size() == OutComponents[2].Samples.Size();
    if (Header.bColorTransform && bSameSizes && (Header.Components[1].Coding.bReversible != Header.Components[0].Coding.bReversible ||
        Header.Components[2].Coding.bReversible != Header.Components[0].Coding.bReversible))
    {
        OutError = FString(TEXT("its colour transform mixes the reversible and irreversible wavelets"));
        return false;
    }

    if (Header.bColorTransform && bSameSizes && Header.Components[0].Coding.bReversible)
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
    else if (Header.bColorTransform && bSameSizes)
    {
        for (int32 Index = 0; Index < Floats[0].Size(); ++Index)
        {
            InverseICT(Floats[0][Index], Floats[1][Index], Floats[2][Index]);
        }
    }

    for (int32 Index = 0; Index < OutComponents.Size(); ++Index)
    {
        FHTJ2KComponent&        Component    = OutComponents[Index];
        const FJ2KNonlinearity& Nonlinearity = Header.Components[Index].Nonlinearity;
        const bool              bTable       = Nonlinearity.Type == NONLINEARITY_TABLE || Nonlinearity.Type == NONLINEARITY_COMPLEMENT_TABLE;
        if (!Header.Components[Index].Coding.bReversible)
        {
            const bool bComplement = Nonlinearity.Type == NONLINEARITY_COMPLEMENT;
            for (int32 Sample = 0; Sample < Component.Samples.Size(); ++Sample)
            {
                Component.Samples[Sample] = bTable ? ConvertThroughTable(Floats[Index][Sample], Nonlinearity) :
                                                     ConvertToInteger(Floats[Index][Sample], Component.BitDepth, Component.bSigned, bComplement);
            }

            continue;
        }

        if (bTable)
        {
            OutError = FString(TEXT("a reversible component uses a nonlinearity table, which this decoder doesn't read"));
            return false;
        }

        const int64 Half = int64(1) << (Component.BitDepth - 1);
        for (int64& Sample : Component.Samples)
        {
            if (Nonlinearity.Type == NONLINEARITY_COMPLEMENT && Component.bSigned)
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
