#include "Core/Misc/Base64.h"
#include "Core/Math/Math.h"

static int32 DecodeBase64Character(uint8 Character)
{
    if (Character >= 'A' && Character <= 'Z')
    {
        return Character - 'A';
    }

    if (Character >= 'a' && Character <= 'z')
    {
        return Character - 'a' + 26;
    }

    if (Character >= '0' && Character <= '9')
    {
        return Character - '0' + 52;
    }

    return Character == '+' ? 62 : Character == '/' ? 63 : -1;
}

void FBase64Decoder::Decode(const uint8* Text, int64 Length, TArray64<uint8>& OutBytes)
{
    // Grown by half at least, as the text may come in many small pieces
    const int64 NumNeeded = OutBytes.Size() + (Length + 3) / 4 * 3;
    if (NumNeeded > OutBytes.Capacity())
    {
        OutBytes.Reserve(Math::Max(NumNeeded, OutBytes.Capacity() + OutBytes.Capacity() / 2));
    }

    for (int64 Index = 0; Index < Length; ++Index)
    {
        const int32 Value = DecodeBase64Character(Text[Index]);
        if (Value < 0)
        {
            continue;
        }

        Bits     = (Bits << 6) | static_cast<uint32>(Value);
        NumBits += 6;
        if (NumBits >= 8)
        {
            NumBits -= 8;
            OutBytes.Add(static_cast<uint8>((Bits >> NumBits) & 0xFF));
        }
    }
}
