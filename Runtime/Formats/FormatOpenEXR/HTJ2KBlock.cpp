#include "Core/Containers/Array.h"
#include "Core/Math/Math.h"
#include "Core/Memory/Memory.h"
#include "FormatOpenEXR/HTJ2KInternal.h"
#include "FormatOpenEXR/HTJ2KTables.h"

#include <bit>

// The HT block decoder of ITU-T T.814, ported from OpenJPH's ojph_block_decoder64 and ojph_block_common (BSD-2-Clause, Copyright Aous Naman,
// Kakadu Software and the University of New South Wales, see LICENSE-OpenJPH.md), its readers taking a byte at a time where OpenJPH takes
// four. A code block's cleanup segment holds three streams: MagSgn forward from its start, and from its end MEL forward and VLC backward,
// sharing the last Scup bytes; the refinement segment after it holds SigProp forward and MagRef backward

// OpenJPH's decoding tables: VLC entries hold e_k << 12 | e_1 << 8 | rho << 4 | u_off << 3 | length, by context << 7 | codeword
class FHTJ2KDecodingTables
{
public:
    static const FHTJ2KDecodingTables& Get()
    {
        static const FHTJ2KDecodingTables Tables;
        return Tables;
    }

    uint16 GetVLC(bool bFirstRow, uint32 Index) const
    {
        return bFirstRow ? FirstRowVLC[Index] : OtherRowVLC[Index];
    }

    uint16 GetUVLC(bool bFirstRow, uint32 Index) const
    {
        return bFirstRow ? FirstRowUVLC[Index] : OtherRowUVLC[Index];
    }

    /** @brief How much of a pair's u values the first line pair's modes add, the first quad's in the low 2 bits and the second's above them */
    uint8 GetBias(bool bFirstRow, uint32 Index) const
    {
        return bFirstRow ? FirstRowBias[Index] : 0;
    }

private:
    static void BuildVLC(const FHTJ2KCode* Codes, uint64 NumCodes, uint16* OutTable)
    {
        for (int32 Index = 0; Index < 1024; ++Index)
        {
            const int32 Codeword = Index & 0x7F;
            const int32 Context  = Index >> 7;
            for (uint64 Code = 0; Code < NumCodes; ++Code)
            {
                const FHTJ2KCode& Entry = Codes[Code];
                if (Entry.Context == Context && Entry.Codeword == (Codeword & ((1 << Entry.Length) - 1)))
                {
                    OutTable[Index] = static_cast<uint16>((Entry.Rho << 4) | (Entry.UOffset << 3) | (Entry.Ek << 12) | (Entry.E1 << 8) | Entry.Length);
                }
            }
        }
    }

    FHTJ2KDecodingTables()
    {
        BuildVLC(HTJ2K_FIRST_ROW_CODES, sizeof(HTJ2K_FIRST_ROW_CODES) / sizeof(FHTJ2KCode), FirstRowVLC);
        BuildVLC(HTJ2K_OTHER_ROW_CODES, sizeof(HTJ2K_OTHER_ROW_CODES) / sizeof(FHTJ2KCode), OtherRowVLC);
        BuildUVLC();
    }

    // U-VLC entries hold u1 << 13 | u0 << 10 | u0 suffix length << 7 | total suffix length << 3 | total prefix length, by mode << 6 | codeword;
    // the first line pair's modes 3 and 4 tell whether a MEL event came with both offsets, and its bias whether the u values start at 2
    void BuildUVLC()
    {
        // By the prefix codeword in the low 3 bits: its length, the suffix length and the prefix's u
        static constexpr uint8 Prefixes[8] = { 3 | (5 << 2) | (5 << 5), 1 | (0 << 2) | (1 << 5), 2 | (0 << 2) | (2 << 5), 1 | (0 << 2) | (1 << 5),
            3 | (1 << 2) | (3 << 5), 1 | (0 << 2) | (1 << 5), 2 | (0 << 2) | (2 << 5), 1 | (0 << 2) | (1 << 5) };

        const auto Pack = [](uint32 TotalPrefix, uint32 TotalSuffix, uint32 FirstSuffix, uint32 First, uint32 Second)
        {
            return static_cast<uint16>(TotalPrefix | (TotalSuffix << 3) | (FirstSuffix << 7) | (First << 10) | (Second << 13));
        };

        for (uint32 Index = 0; Index < 256 + 64; ++Index)
        {
            const uint32 Mode = Index >> 6;
            uint32       Bits = Index & 0x3F;
            if (Mode == 1 || Mode == 2)
            {
                const uint32 Prefix = Prefixes[Bits & 0x7];
                const uint32 Suffix = (Prefix >> 2) & 0x7;
                FirstRowUVLC[Index] = Pack(Prefix & 0x3, Suffix, Mode == 1 ? Suffix : 0, Mode == 1 ? Prefix >> 5 : 0, Mode == 1 ? 0 : Prefix >> 5);
            }
            else if (Mode == 3 || Mode == 4)
            {
                const uint32 First = Prefixes[Bits & 0x7];
                Bits >>= First & 0x3;
                const uint32 Second = Prefixes[Bits & 0x7];
                if (Mode == 3 && (First & 0x3) == 3)
                {
                    // The first u is 5 or more, the second 1 or 2 from one bit
                    FirstRowUVLC[Index] = Pack((First & 0x3) + 1, (First >> 2) & 0x7, (First >> 2) & 0x7, First >> 5, (Bits & 1) + 1);
                    FirstRowBias[Index] = 4;
                }
                else
                {
                    const uint32 Offset = Mode == 4 ? 2 : 0;
                    FirstRowUVLC[Index] = Pack((First & 0x3) + (Second & 0x3), ((First >> 2) & 0x7) + ((Second >> 2) & 0x7), (First >> 2) & 0x7, (First >> 5) + Offset, (Second >> 5) + Offset);
                    FirstRowBias[Index] = Mode == 4 ? 10 : 0;
                }
            }
        }

        for (uint32 Index = 0; Index < 256; ++Index)
        {
            const uint32 Mode = Index >> 6;
            uint32       Bits = Index & 0x3F;
            if (Mode == 1 || Mode == 2)
            {
                const uint32 Prefix = Prefixes[Bits & 0x7];
                const uint32 Suffix = (Prefix >> 2) & 0x7;
                OtherRowUVLC[Index] = Pack(Prefix & 0x3, Suffix, Mode == 1 ? Suffix : 0, Mode == 1 ? Prefix >> 5 : 0, Mode == 1 ? 0 : Prefix >> 5);
            }
            else if (Mode == 3)
            {
                const uint32 First = Prefixes[Bits & 0x7];
                Bits >>= First & 0x3;
                const uint32 Second = Prefixes[Bits & 0x7];
                OtherRowUVLC[Index] = Pack((First & 0x3) + (Second & 0x3), ((First >> 2) & 0x7) + ((Second >> 2) & 0x7), (First >> 2) & 0x7, First >> 5, Second >> 5);
            }
        }
    }

    uint16 FirstRowVLC[1024]       = {};
    uint16 OtherRowVLC[1024]       = {};
    uint16 FirstRowUVLC[256 + 64]  = {};
    uint8  FirstRowBias[256 + 64]  = {};
    uint16 OtherRowUVLC[256]       = {};
};

// MEL: forward, a byte after 0xFF giving 7 bits, the segment's last byte with its low nibble set, and 0xFF past its end. Each run is twice
// the zero events it holds, plus 1 when a one event ends it
class FMelReader
{
public:
    FMelReader(const uint8* Block, int32 CleanupLength, int32 Suffix)
        : Data(Block + CleanupLength - Suffix)
        , Size(Suffix - 1)
    {
    }

    int32 GetRun()
    {
        static constexpr int32 Exponents[13] = { 0, 0, 0, 1, 1, 1, 2, 2, 2, 3, 3, 4, 5 };

        const int32 Exponent = Exponents[State];
        if (ReadBits(1))
        {
            State = Math::Min(State + 1, 12);
            return ((1 << Exponent) - 1) << 1;
        }

        const int32 Run = static_cast<int32>(ReadBits(Exponent));
        State = Math::Max(State - 1, 0);
        return (Run << 1) + 1;
    }

private:
    uint32 ReadBits(int32 Count)
    {
        while (NumBits < Count)
        {
            uint32 Byte = Size > 0 ? *Data : 0xFF;
            Byte = Size == 1 ? (Byte | 0xF) : Byte;
            Data += Size > 0 ? 1 : 0;
            Size -= Size > 0 ? 1 : 0;

            const int32 ByteBits = bUnstuff ? 7 : 8;
            Bits     = (Bits << ByteBits) | (Byte & ((1u << ByteBits) - 1));
            NumBits += ByteBits;
            bUnstuff = (Byte & 0xFF) == 0xFF;
        }

        NumBits -= Count;
        return static_cast<uint32>((Bits >> NumBits) & ((1ull << Count) - 1));
    }

    const uint8* Data;
    int32        Size;
    uint64       Bits     = 0;
    int32        NumBits  = 0;
    bool         bUnstuff = false;
    int32        State    = 0;
};

// VLC and MagRef: backward, a byte that follows one above 0x8F and has its low 7 bits set giving 7 bits, and 0 past the segment's start;
// bits come out least significant first
class FReverseReader
{
public:
    // VLC starts in the upper nibble of the byte before the cleanup segment's last
    static FReverseReader ForVLC(const uint8* Block, int32 CleanupLength, int32 Suffix)
    {
        FReverseReader Reader;
        Reader.Data = Block + CleanupLength - 2;
        Reader.Size = Suffix - 2;

        uint8       Nibble = static_cast<uint8>(*Reader.Data-- >> 4);
        const uint8 Drop   = (Nibble & 0x7) == 0x7 ? 1 : 0;
        Nibble = static_cast<uint8>(Nibble & (0xFu >> Drop));
        Reader.Bits     = Nibble;
        Reader.NumBits  = 4 - Drop;
        Reader.bUnstuff = Nibble > 0x8;
        Reader.bMask    = true;
        return Reader;
    }

    static FReverseReader ForMagRef(const uint8* Block, int32 CleanupLength, int32 RefinementLength)
    {
        FReverseReader Reader;
        Reader.Data     = Block + CleanupLength + RefinementLength - 1;
        Reader.Size     = RefinementLength;
        Reader.bUnstuff = true;
        return Reader;
    }

    uint64 Fetch()
    {
        while (NumBits <= 56)
        {
            uint8 Byte = 0;
            if (Size > 0)
            {
                Byte = *Data--;
                --Size;
            }

            const uint8 Drop = (bUnstuff && (Byte & 0x7F) == 0x7F) ? 1 : 0;
            Byte = bMask ? static_cast<uint8>(Byte & (0xFFu >> Drop)) : Byte;
            Bits     |= uint64(Byte) << NumBits;
            NumBits  += 8 - Drop;
            bUnstuff  = Byte > 0x8F;
        }

        return Bits;
    }

    uint64 Advance(uint32 Count)
    {
        Bits    >>= Count;
        NumBits  -= Count;
        return Bits;
    }

private:
    const uint8* Data     = nullptr;
    int32        Size     = 0;
    uint64       Bits     = 0;
    uint32       NumBits  = 0;
    bool         bUnstuff = false;
    bool         bMask    = false;
};

// MagSgn and SigProp: forward, a byte after 0xFF giving its low 7 bits, and Fill past the segment's end; bits come out least significant first
class FForwardReader
{
public:
    FForwardReader(const uint8* InData, int32 InSize, uint8 InFill)
        : Data(InData)
        , Size(InSize)
        , Fill(InFill)
    {
    }

    uint64 Fetch()
    {
        while (NumBits <= 56)
        {
            uint8 Byte = Fill;
            if (Size > 0)
            {
                Byte = *Data++;
                --Size;
            }

            const uint8 Drop = bUnstuff ? 1 : 0;
            Byte      = static_cast<uint8>(Byte & (0xFFu >> Drop));
            bUnstuff  = Byte == 0xFF;
            Bits     |= uint64(Byte) << NumBits;
            NumBits  += 8 - Drop;
        }

        return Bits;
    }

    void Advance(uint32 Count)
    {
        Bits    >>= Count;
        NumBits  -= Count;
    }

private:
    const uint8* Data;
    int32        Size;
    uint8        Fill;
    uint64       Bits     = 0;
    uint32       NumBits  = 0;
    bool         bUnstuff = false;
};

// One sample's magnitude and sign from MagSgn when the quad says it's significant: m_n bits, the e_1 bit above them and half a bin below, at
// the plane P; returns the value with the sign in bit 63, and sets OutMagnitude for the exponent of the next line pair
static uint64 DecodeSample(FForwardReader& MagSgn, uint32 Info, uint32 Bit, uint32 Exponent, uint32 Plane, uint64& OutMagnitude)
{
    OutMagnitude = 0;
    if ((Info & (1u << (4 + Bit))) == 0)
    {
        return 0;
    }

    const uint64 Bits  = MagSgn.Fetch();
    const uint32 Count = Exponent - ((Info >> (12 + Bit)) & 1);
    MagSgn.Advance(Count);

    uint64 Magnitude = Bits & ((1ull << Count) - 1);
    Magnitude       |= uint64((Info >> (8 + Bit)) & 1) << Count;
    Magnitude       |= 1;
    OutMagnitude     = Magnitude;
    return (Bits << 63) | ((Magnitude + 2) << (Plane - 1));
}

// One line pair of quads: each quad's VLC entry from its context, the MEL deciding the quads with no significant neighbours, then the u values
// of each pair of quads from U-VLC. Scratch holds per quad its VLC entry and u, 4 entries to two quads
static void DecodeQuadRow(const FHTJ2KDecodingTables& Tables, bool bFirst, uint32 Width, uint16* Row, int64 AboveOffset, FMelReader& Mel, int32& Run, FReverseReader& VLC)
{
    uint32 Context = 0;
    for (uint32 X = 0; X < Width; Row += 4)
    {
        const uint16* Above = Row - AboveOffset;
        if (!bFirst)
        {
            Context |= (Above[0] & 0xA0u) << 2;
            Context |= (Above[2] & 0x20u) << 4;
        }

        uint64 Bits  = VLC.Fetch();
        uint16 First = Tables.GetVLC(bFirst, Context + uint32(Bits & 0x7F));
        if (Context == 0)
        {
            Run  -= 2;
            First = Run == -1 ? First : 0;
            Run   = Run < 0 ? Mel.GetRun() : Run;
        }

        Row[0] = First;
        X     += 2;

        if (bFirst)
        {
            Context = ((First & 0x10u) << 3) | ((First & 0xE0u) << 2);
        }
        else
        {
            Context  = ((First & 0x40u) << 2) | ((First & 0x80u) << 1);
            Context |= Above[0] & 0x80;
            Context |= (Above[2] & 0xA0u) << 2;
            Context |= (Above[4] & 0x20u) << 4;
        }

        Bits = VLC.Advance(First & 0x7);
        uint16 Second = Tables.GetVLC(bFirst, Context + uint32(Bits & 0x7F));
        if (Context == 0 && X < Width)
        {
            Run   -= 2;
            Second = Run == -1 ? Second : 0;
            Run    = Run < 0 ? Mel.GetRun() : Run;
        }

        Second = X < Width ? Second : 0;
        Row[2] = Second;
        X     += 2;

        if (bFirst)
        {
            Context = ((Second & 0x10u) << 3) | ((Second & 0xE0u) << 2);
        }
        else
        {
            Context  = ((Second & 0x40u) << 2) | ((Second & 0x80u) << 1);
            Context |= Above[2] & 0x80;
        }

        Bits = VLC.Advance(Second & 0x7);

        // Both quads' u offsets set on the first line pair take a MEL event, which picks between the two ways U-VLC codes them
        uint32 Mode = ((First & 0x8u) << 3) | ((Second & 0x8u) << 4);
        if (bFirst && Mode == 0xC0)
        {
            Run  -= 2;
            Mode += Run == -1 ? 0x40 : 0;
            Run   = Run < 0 ? Mel.GetRun() : Run;
        }

        const uint32 Index = Mode + uint32(Bits & 0x3F);
        uint32       Entry = Tables.GetUVLC(bFirst, Index);
        const uint32 Bias  = Tables.GetBias(bFirst, Index);
        Bits   = VLC.Advance(Entry & 0x7);
        Entry >>= 3;

        uint32       Length = Entry & 0xF;
        const uint32 Suffix = uint32(Bits & ((1u << Length) - 1));
        Bits   = VLC.Advance(Length);
        Entry >>= 4;
        Length = Entry & 0x7;
        Entry >>= 3;

        uint32 FirstU  = (Entry & 7) + (Suffix & ~(0xFFu << Length));
        uint32 SecondU = (Entry >> 3) + (Suffix >> Length);

        // A u above 32, after its bias, takes 4 more bits
        if (int32(FirstU) - int32(Bias & 0x3) > 32)
        {
            FirstU += uint32(Bits & 0xF) << 2;
            Bits    = VLC.Advance(4);
        }

        if (int32(SecondU) - int32(Bias >> 2) > 32)
        {
            SecondU += uint32(Bits & 0xF) << 2;
            Bits     = VLC.Advance(4);
        }

        // The first line pair's u has kappa 1 added already
        Row[1] = static_cast<uint16>(FirstU + (bFirst ? 1 : 0));
        Row[3] = static_cast<uint16>(SecondU + (bFirst ? 1 : 0));
    }

    Row[0] = Row[1] = 0;
}

bool HTJ2KBlock::Decode(const uint8* Block, uint32 MissingMSBs, uint32 NumPasses, uint32 CleanupLength, uint32 RefinementLength, uint32 Width, uint32 Height, uint32 Stride, bool bStripeCausal, uint64* Output)
{
    const FHTJ2KDecodingTables& Tables = FHTJ2KDecodingTables::Get();

    NumPasses = (NumPasses > 1 && RefinementLength == 0) ? 1 : NumPasses;
    // The planes below the cleanup pass's need room for SigProp and MagRef
    if (NumPasses > 3 || CleanupLength < 2 || Width > 1024 || Height > 1024 || Width * Height > 4096 || MissingMSBs > 60)
    {
        return false;
    }

    // The least significant plane the cleanup pass reaches
    const uint32 Plane = 62 - MissingMSBs;

    const int32 Lcup   = static_cast<int32>(CleanupLength);
    const int32 Suffix = (int32(Block[Lcup - 1]) << 4) + (Block[Lcup - 2] & 0xF);
    if (Suffix < 2 || Suffix > Lcup || Suffix > 4079)
    {
        return false;
    }

    // Per quad, its VLC entry and u, a line of quads every ScratchStride entries with room either side
    TArray<uint16> Scratch;
    Scratch.Reset(8 * 513, 0);
    const uint32 ScratchStride = ((Width + 2u) + 7u) & ~7u;
    const uint32 ExponentLimit = MissingMSBs + 2;

    {
        FMelReader     Mel(Block, Lcup, Suffix);
        FReverseReader VLC = FReverseReader::ForVLC(Block, Lcup, Suffix);
        int32          Run = Mel.GetRun();

        DecodeQuadRow(Tables, true, Width, Scratch.Data(), 0, Mel, Run, VLC);
        for (uint32 Y = 2; Y < Height; Y += 2)
        {
            DecodeQuadRow(Tables, false, Width, Scratch.Data() + (Y >> 1) * ScratchStride, ScratchStride, Mel, Run, VLC);
        }
    }

    {
        // Each column pair's magnitude bits from the line pair above, whose largest exponent sets the next pair's kappa
        TArray<uint64> Magnitudes;
        Magnitudes.Reset(512 + 4, 0ull);

        FForwardReader MagSgn(Block, Lcup - Suffix, 0xFF);
        for (uint32 Y = 0; Y < Height; Y += 2)
        {
            const uint16* Quad     = Scratch.Data() + (Y >> 1) * ScratchStride;
            uint64*       Column   = Magnitudes.Data();
            uint64*       Out      = Output + uint64(Y) * Stride;
            uint64        Previous = 0;
            for (uint32 X = 0; X < Width; Quad += 2, ++Column)
            {
                const uint32 Info = Quad[0];
                uint32       U    = Quad[1];
                if (Y > 0)
                {
                    // kappa is 1, or the largest exponent above when gamma says the quad has more than one significant sample
                    uint32 Gamma = Info & 0xF0;
                    Gamma &= Gamma - 0x10;
                    const uint32 Emax = 63 - static_cast<uint32>(std::countl_zero(2 | Column[0] | Column[1]));
                    U += Gamma ? Emax : 1;
                }

                if (U > ExponentLimit)
                {
                    return false;
                }

                uint64 Magnitude = 0;
                Out[0] = DecodeSample(MagSgn, Info, 0, U, Plane, Magnitude);
                uint64 Lower = 0;
                Out[Stride] = DecodeSample(MagSgn, Info, 1, U, Plane, Lower);
                Column[0] = Previous | Lower;
                Previous  = 0;
                ++Out;
                if (++X >= Width)
                {
                    ++Column;
                    break;
                }

                Out[0] = DecodeSample(MagSgn, Info, 2, U, Plane, Magnitude);
                Out[Stride] = DecodeSample(MagSgn, Info, 3, U, Plane, Lower);
                Previous = Lower;
                ++Out;
                ++X;
            }

            Column[0] = Previous;
        }
    }

    if (NumPasses < 2)
    {
        return true;
    }

    // Significance by 4 x 4 groups: 4 bits a column, rows down within it, from the cleanup pass's quads
    uint16* const Sigma        = Scratch.Data();
    uint32        SigmaStride  = (Width + 3u) >> 2;
    SigmaStride = ((SigmaStride + 2u) + 7u) & ~7u;
    {
        uint32 Y = 0;
        for (; Y < Height; Y += 4)
        {
            const uint16* Quad  = Scratch.Data() + (Y >> 1) * ScratchStride;
            uint16*       Group = Sigma + (Y >> 2) * SigmaStride;
            for (uint32 X = 0; X < Width; X += 4, Quad += 4, ++Group)
            {
                uint32 Top    = ((Quad[0] & 0x30u) >> 4) | ((Quad[0] & 0xC0u) >> 2);
                Top          |= ((Quad[2] & 0x30u) << 4) | ((Quad[2] & 0xC0u) << 6);
                uint32 Bottom = ((Quad[ScratchStride] & 0x30u) >> 2) | (Quad[ScratchStride] & 0xC0u);
                Bottom       |= ((Quad[2 + ScratchStride] & 0x30u) << 6) | ((Quad[2 + ScratchStride] & 0xC0u) << 8);
                Group[0] = static_cast<uint16>(Top | Bottom);
            }

            Group[0] = 0;
        }

        uint16* Group = Sigma + (Y >> 2) * SigmaStride;
        for (uint32 X = 0; X < Width; X += 4, ++Group)
        {
            Group[0] = 0;
        }

        Group[0] = 0;
    }

    // SigProp: samples next to significant ones take a significance bit, and those that become significant a sign bit
    {
        const auto LoadPair = [](const uint16* Groups)
        {
            return uint32(Groups[0]) | (uint32(Groups[1]) << 16);
        };

        uint16 PreviousRow[256 + 8] = {};
        FForwardReader SigProp(Block + CleanupLength, static_cast<int32>(RefinementLength), 0);
        for (uint32 Y = 0; Y < Height; Y += 4)
        {
            uint32 Pattern = 0xFFFFu;
            if (Height - Y < 4)
            {
                Pattern = Height - Y < 2 ? 0x1111u : (Height - Y < 3 ? 0x3333u : 0x7777u);
            }

            uint32        Previous     = 0;
            uint16*       PreviousSig  = PreviousRow;
            uint16*       CurrentSig   = Sigma + (Y >> 2) * SigmaStride;
            uint64* const Rows         = Output + uint64(Y) * Stride;
            for (uint32 X = 0; X < Width; X += 4, ++CurrentSig, ++PreviousSig)
            {
                const int32 Past = Math::Max(int32(X) + 4 - int32(Width), 0);
                Pattern >>= Past * 4;

                const uint32 Above = LoadPair(PreviousSig);
                const uint32 Below = LoadPair(CurrentSig + SigmaStride);
                uint32       Outer = (Above & 0x88888888) >> 3;
                Outer |= bStripeCausal ? 0 : (Below & 0x11111111) << 3;

                const uint32 Current = LoadPair(CurrentSig);
                uint32       Members = Current;
                Members |= (Current & 0x77777777) << 1;
                Members |= (Current & 0xEEEEEEEE) >> 1;
                Members |= Outer;
                const uint32 Spread = Members;
                Members |= Spread << 4;
                Members |= Spread >> 4;
                Members |= Previous >> 12;
                Members &= Pattern;
                Members &= ~Current;

                uint32 NewSig = Members;
                if (NewSig)
                {
                    uint64       Codeword  = SigProp.Fetch();
                    uint32       Consumed  = 0;
                    uint32       ColumnMask = 0xFu;
                    const uint32 Unsig     = ~Current & Pattern;
                    for (int32 Shift = 0; Shift < 16; Shift += 4, ColumnMask <<= 4)
                    {
                        if ((ColumnMask & NewSig) == 0)
                        {
                            continue;
                        }

                        // A sample found significant makes its neighbours below and beside candidates too
                        static constexpr uint32 Spreads[4] = { 0x33u, 0x76u, 0xECu, 0xC8u };
                        uint32 SampleMask = 0x1111u & ColumnMask;
                        for (int32 Row = 0; Row < 4; ++Row, SampleMask <<= 1)
                        {
                            if (NewSig & SampleMask)
                            {
                                NewSig &= ~SampleMask;
                                if (Codeword & 1)
                                {
                                    NewSig |= (Spreads[Row] << Shift) & Unsig;
                                }

                                Codeword >>= 1;
                                ++Consumed;
                            }
                        }
                    }

                    if (NewSig)
                    {
                        uint64* Sample = Rows + X;
                        const uint64 Value = 3ull << (Plane - 2);
                        ColumnMask = 0xFu;
                        for (int32 Column = 0; Column < 4; ++Column, ++Sample, ColumnMask <<= 4)
                        {
                            if ((ColumnMask & NewSig) == 0)
                            {
                                continue;
                            }

                            uint32 SampleMask = 0x1111u & ColumnMask;
                            for (int32 Row = 0; Row < 4; ++Row, SampleMask += SampleMask)
                            {
                                if (NewSig & SampleMask)
                                {
                                    Sample[uint64(Row) * Stride] = (Codeword << 63) | Value;
                                    Codeword >>= 1;
                                    ++Consumed;
                                }
                            }
                        }
                    }

                    SigProp.Advance(Consumed);
                }

                NewSig |= Current;
                *PreviousSig = static_cast<uint16>(NewSig);

                const uint32 Integrated = NewSig;
                NewSig |= (Integrated & 0x7777) << 1;
                NewSig |= (Integrated & 0xEEEE) >> 1;
                Previous = (NewSig | Outer) & 0xF000;
            }
        }
    }

    if (NumPasses < 3)
    {
        return true;
    }

    // MagRef: every sample significant in the cleanup pass refines its bin by one bit
    FReverseReader MagRef = FReverseReader::ForMagRef(Block, Lcup, static_cast<int32>(RefinementLength));
    const uint64   Half   = 1ull << (Plane - 2);
    for (uint32 Y = 0; Y < Height; Y += 4)
    {
        const uint16* CurrentSig = Sigma + (Y >> 2) * SigmaStride;
        uint64* const Rows       = Output + uint64(Y) * Stride;
        for (uint32 X = 0; X < Width; X += 8, CurrentSig += 2)
        {
            uint32       Codeword   = static_cast<uint32>(MagRef.Fetch());
            const uint32 Sig        = uint32(CurrentSig[0]) | (uint32(CurrentSig[1]) << 16);
            uint32       ColumnMask = 0xFu;
            for (int32 Column = 0; Sig && Column < 8; ++Column, ColumnMask <<= 4)
            {
                if ((Sig & ColumnMask) == 0)
                {
                    continue;
                }

                uint64* Sample     = Rows + X + Column;
                uint32  SampleMask = 0x11111111u & ColumnMask;
                for (int32 Row = 0; Row < 4; ++Row, SampleMask += SampleMask, Sample += Stride)
                {
                    if (Sig & SampleMask)
                    {
                        const uint64 Symbol = ((1ull - (Codeword & 1)) << (Plane - 1)) | Half;
                        Sample[0] ^= Symbol;
                        Codeword >>= 1;
                    }
                }
            }

            MagRef.Advance(static_cast<uint32>(std::popcount(Sig)));
        }
    }

    return true;
}
