#include "SourceFormats/Exif.h"

// After the Exif 2.3 specification: a TIFF header, then the first IFD's 12-byte entries of tag, type, count and value
static uint32 ReadInteger(const uint8* Bytes, int32 Size, bool bBigEndian)
{
    uint32 Value = 0;
    for (int32 Index = 0; Index < Size; ++Index)
    {
        Value |= uint32(Bytes[bBigEndian ? Index : Size - 1 - Index]) << ((Size - 1 - Index) * 8);
    }

    return Value;
}

uint16 Exif::ReadOrientation(const uint8* Data, uint64 Size)
{
    static constexpr uint16 TagOrientation = 0x0112;
    static constexpr uint16 TypeShort      = 3;

    if (!Data || Size < 8 || !((Data[0] == 'I' && Data[1] == 'I') || (Data[0] == 'M' && Data[1] == 'M')))
    {
        return 0;
    }

    const bool   bBigEndian = Data[0] == 'M';
    const uint32 IFDOffset  = ReadInteger(Data + 4, 4, bBigEndian);
    if (uint64(IFDOffset) + 2 > Size)
    {
        return 0;
    }

    const uint32 NumEntries = ReadInteger(Data + IFDOffset, 2, bBigEndian);
    for (uint32 Entry = 0; Entry < NumEntries; ++Entry)
    {
        const uint64 At = uint64(IFDOffset) + 2 + uint64(Entry) * 12;
        if (At + 12 > Size)
        {
            break;
        }

        const uint8* Field = Data + At;
        if (ReadInteger(Field, 2, bBigEndian) == TagOrientation && ReadInteger(Field + 2, 2, bBigEndian) == TypeShort)
        {
            const uint32 Orientation = ReadInteger(Field + 8, 2, bBigEndian);
            return Orientation >= 1 && Orientation <= 8 ? static_cast<uint16>(Orientation) : 0;
        }
    }

    return 0;
}

const CHAR_T* Exif::DescribeOrientation(uint16 Orientation)
{
    switch (Orientation)
    {
        case 1:  return TEXT("as stored");
        case 2:  return TEXT("mirrored left to right");
        case 3:  return TEXT("turned 180 degrees");
        case 4:  return TEXT("mirrored top to bottom");
        case 5:  return TEXT("mirrored along its main diagonal");
        case 6:  return TEXT("turned 90 degrees clockwise");
        case 7:  return TEXT("mirrored along its other diagonal");
        case 8:  return TEXT("turned 90 degrees anticlockwise");
        default: return TEXT("in no orientation Exif names");
    }
}
