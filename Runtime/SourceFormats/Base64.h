#pragma once
#include "Core/Containers/Array.h"

// Decodes base64 text, which may come in pieces, its bits carried from one to the next; what isn't of base64's alphabet, padding and white
// space among it, is passed over
class SOURCEFORMATS_API FBase64Decoder
{
public:
    void Decode(const uint8* Text, int64 Length, TArray64<uint8>& OutBytes);

private:
    uint32 Bits    = 0;
    int32  NumBits = 0;
};
