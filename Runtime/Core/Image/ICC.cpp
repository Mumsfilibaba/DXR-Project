#include "Core/Image/ICC.h"
#include "Core/Misc/ByteOrder.h"

static constexpr uint32 HEADER_SIZE    = 128;
static constexpr uint32 TAG_ENTRY_SIZE = 12;
static constexpr uint32 MAX_TAGS       = 1024;

static constexpr uint32 MakeSignature(char A, char B, char C, char D)
{
    return (uint32(uint8(A)) << 24) | (uint32(uint8(B)) << 16) | (uint32(uint8(C)) << 8) | uint32(uint8(D));
}

static constexpr uint32 SIGNATURE_PROFILE     = MakeSignature('a', 'c', 's', 'p');
static constexpr uint32 SIGNATURE_DESCRIPTION = MakeSignature('d', 'e', 's', 'c');
static constexpr uint32 SIGNATURE_UNICODE     = MakeSignature('m', 'l', 'u', 'c');
static constexpr uint32 SIGNATURE_RGB         = MakeSignature('R', 'G', 'B', ' ');

// A version 2 textDescriptionType's ASCII invariant description
static void ReadTextDescription(const uint8* Tag, uint32 Size, FString& OutDescription)
{
    if (Size < 12)
    {
        return;
    }

    const uint32 Count = ByteOrder::ReadBigEndian<uint32>(Tag + 8);
    for (uint32 Index = 0; Index < Count && 12 + Index < Size && Tag[12 + Index] != 0; ++Index)
    {
        OutDescription += static_cast<CHAR_T>(Tag[12 + Index] < 128 ? Tag[12 + Index] : '?');
    }
}

// A version 4 multiLocalizedUnicodeType's English record, or its first that lies within the tag, from UTF-16BE
static void ReadUnicodeDescription(const uint8* Tag, uint32 Size, FString& OutDescription)
{
    if (Size < 16)
    {
        return;
    }

    const uint32 NumRecords = ByteOrder::ReadBigEndian<uint32>(Tag + 8);
    const uint32 RecordSize = ByteOrder::ReadBigEndian<uint32>(Tag + 12);
    if (RecordSize < 12)
    {
        return;
    }

    const uint8* Chosen = nullptr;
    for (uint32 Record = 0; Record < NumRecords && Record < MAX_TAGS; ++Record)
    {
        const uint64 At = 16 + uint64(Record) * RecordSize;
        if (At + 12 > Size)
        {
            break;
        }

        const uint8* Entry  = Tag + At;
        const uint32 Length = ByteOrder::ReadBigEndian<uint32>(Entry + 4);
        const uint32 Offset = ByteOrder::ReadBigEndian<uint32>(Entry + 8);
        if (uint64(Offset) + Length > Size)
        {
            continue;
        }

        if (!Chosen || (Entry[0] == 'e' && Entry[1] == 'n' && !(Chosen[0] == 'e' && Chosen[1] == 'n')))
        {
            Chosen = Entry;
        }
    }

    if (!Chosen)
    {
        return;
    }

    const uint32 Length = ByteOrder::ReadBigEndian<uint32>(Chosen + 4);
    const uint32 Offset = ByteOrder::ReadBigEndian<uint32>(Chosen + 8);
    for (uint32 Index = 0; Index + 1 < Length; Index += 2)
    {
        const uint32 Unit = ByteOrder::ReadBigEndian<uint16>(Tag + Offset + Index);
        if (Unit == 0)
        {
            break;
        }

        OutDescription += static_cast<CHAR_T>(Unit < 128 || sizeof(CHAR_T) > 1 ? Unit : '?');
    }
}

bool ICC::Read(const uint8* Data, uint64 Size, FICCProfile& OutProfile, FString& OutError)
{
    OutProfile = FICCProfile();
    if (!Data || Size < HEADER_SIZE + 4 || ByteOrder::ReadBigEndian<uint32>(Data + 36) != SIGNATURE_PROFILE)
    {
        OutError = FString(TEXT("it isn't an ICC profile"));
        return false;
    }

    OutProfile.MajorVersion = Data[8];
    OutProfile.ColorSpace   = ByteOrder::ReadBigEndian<uint32>(Data + 16);

    const uint32 NumTags = ByteOrder::ReadBigEndian<uint32>(Data + HEADER_SIZE);
    if (NumTags > MAX_TAGS || HEADER_SIZE + 4 + uint64(NumTags) * TAG_ENTRY_SIZE > Size)
    {
        OutError = FString(TEXT("its tag table runs past its end"));
        return false;
    }

    for (uint32 Index = 0; Index < NumTags; ++Index)
    {
        const uint8* Entry     = Data + HEADER_SIZE + 4 + uint64(Index) * TAG_ENTRY_SIZE;
        const uint32 Signature = ByteOrder::ReadBigEndian<uint32>(Entry);
        const uint32 Offset    = ByteOrder::ReadBigEndian<uint32>(Entry + 4);
        const uint32 TagSize   = ByteOrder::ReadBigEndian<uint32>(Entry + 8);
        if (Signature != SIGNATURE_DESCRIPTION || TagSize < 8 || uint64(Offset) + TagSize > Size)
        {
            continue;
        }

        const uint8* Tag  = Data + Offset;
        const uint32 Type = ByteOrder::ReadBigEndian<uint32>(Tag);
        if (Type == SIGNATURE_DESCRIPTION)
        {
            ReadTextDescription(Tag, TagSize, OutProfile.Description);
        }
        else if (Type == SIGNATURE_UNICODE)
        {
            ReadUnicodeDescription(Tag, TagSize, OutProfile.Description);
        }

        break;
    }

    return true;
}

bool ICC::IsSRGB(const FICCProfile& Profile)
{
    if (Profile.ColorSpace != SIGNATURE_RGB)
    {
        return false;
    }

    // Linear sRGB goes by nearly the same name, "g10" being a gamma of 1.0 in the elle profiles, as do scRGB (IEC 61966-2-2) and opRGB (2-5)
    const FString Description = Profile.Description.ToLower();
    if (Description.Contains(TEXT("linear")) || Description.Contains(TEXT("g10")))
    {
        return false;
    }

    return Description.Contains(TEXT("srgb")) || Description.Contains(TEXT("61966-2.1")) || Description.Contains(TEXT("61966-2-1"));
}
