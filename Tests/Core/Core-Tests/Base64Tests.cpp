#include "Base64Tests.h"

#include <Core/Misc/Base64.h>
#include <Core/Templates/CString.h>

#include "TestCommon/TestMacros.h"

static bool DecodesTo(std::initializer_list<const ANSICHAR*> Pieces, std::initializer_list<uint8> Expected)
{
    FBase64Decoder   Decoder;
    TArray64<uint8>  Bytes;
    for (const ANSICHAR* Piece : Pieces)
    {
        Decoder.Decode(reinterpret_cast<const uint8*>(Piece), TCString<ANSICHAR>::Strlen(Piece), Bytes);
    }

    if (Bytes.Size() != static_cast<int64>(Expected.size()))
    {
        return false;
    }

    int64 Index = 0;
    for (const uint8 Byte : Expected)
    {
        if (Bytes[Index++] != Byte)
        {
            return false;
        }
    }

    return true;
}

bool Base64_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("RFC 4648's own examples, with every length of padding and without any"));
    {
        TEST_EXPECT(DecodesTo({ "" }, {}) && DecodesTo({ "Zg==" }, { 'f' }) && DecodesTo({ "Zm8=" }, { 'f', 'o' }) && DecodesTo({ "Zm9v" }, { 'f', 'o', 'o' }));
        TEST_EXPECT(DecodesTo({ "Zm9vYg==" }, { 'f', 'o', 'o', 'b' }) && DecodesTo({ "Zm9vYmFy" }, { 'f', 'o', 'o', 'b', 'a', 'r' }) && DecodesTo({ "Zm9vYg" }, { 'f', 'o', 'o', 'b' }));
    }

    TEST_SECTION(TEXT("The whole alphabet, from the first value to the last"));
    {
        TEST_EXPECT(DecodesTo({ "ABCDEFGHIJKLMNOP" }, { 0x00, 0x10, 0x83, 0x10, 0x51, 0x87, 0x20, 0x92, 0x8B, 0x30, 0xD3, 0x8F }));
        TEST_EXPECT(DecodesTo({ "QRSTUVWXYZabcdef" }, { 0x41, 0x14, 0x93, 0x51, 0x55, 0x97, 0x61, 0x96, 0x9B, 0x71, 0xD7, 0x9F }));
        TEST_EXPECT(DecodesTo({ "ghijklmnopqrstuv" }, { 0x82, 0x18, 0xA3, 0x92, 0x59, 0xA7, 0xA2, 0x9A, 0xAB, 0xB2, 0xDB, 0xAF }));
        TEST_EXPECT(DecodesTo({ "wxyz0123456789+/" }, { 0xC3, 0x1C, 0xB3, 0xD3, 0x5D, 0xB7, 0xE3, 0x9E, 0xBB, 0xF3, 0xDF, 0xBF }));
    }

    TEST_SECTION(TEXT("Text that comes in pieces, cut anywhere, and with line ends and spaces in it"));
    {
        TEST_EXPECT(DecodesTo({ "Z", "m9", "", "vYm", "Fy" }, { 'f', 'o', 'o', 'b', 'a', 'r' }));
        TEST_EXPECT(DecodesTo({ "Zm9v\r\n  Ym\tFy\n" }, { 'f', 'o', 'o', 'b', 'a', 'r' }));

        // Many pieces of a length that isn't a whole number of bytes: room that's grown stays, and grows seldom
        TArray<uint8>   Text;
        FBase64Decoder  Decoder;
        TArray64<uint8> Bytes;
        int32           NumGrown   = 0;
        bool            bNeverLess = true;
        for (int32 Piece = 0; Piece < 4000; ++Piece)
        {
            Text.Clear();
            for (int32 Index = 0; Index < 77; ++Index)
            {
                Text.Add(static_cast<uint8>("Zm9vYmFy"[(Piece * 77 + Index) % 8]));
            }

            const int64 Capacity = Bytes.Capacity();
            Decoder.Decode(Text.Data(), Text.Size(), Bytes);
            NumGrown  += Bytes.Capacity() != Capacity ? 1 : 0;
            bNeverLess = bNeverLess && Bytes.Capacity() >= Capacity;
        }

        bool bSame = Bytes.Size() == int64(4000) * 77 * 6 / 8;
        for (int64 Index = 0; Index < Bytes.Size(); ++Index)
        {
            bSame = bSame && Bytes[Index] == static_cast<uint8>("foobar"[Index % 6]);
        }

        TEST_EXPECT(bSame && bNeverLess && NumGrown < 40);
    }

    TEST_END();
}
