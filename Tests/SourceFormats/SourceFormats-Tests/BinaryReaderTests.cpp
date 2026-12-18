#include "SourceFormatsTests.h"

#include <SourceFormats/BinaryReader.h>

#include "TestCommon/TestMacros.h"

bool BinaryReader_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Values are read in either byte order, whatever the machine's"));
    {
        const uint8 Bytes[] =
        {
            0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
            0x00, 0x00, 0x80, 0x3F,                         // 1.0f little-endian
            0x3F, 0x80, 0x00, 0x00,                         // 1.0f big-endian
            0xFF, 0xFE,
        };

        FBinaryReader Little(Bytes, sizeof(Bytes));
        TEST_EXPECT(Little.ReadUInt16() == 0x0201 && Little.ReadUInt32() == 0x06050403 && Little.ReadUInt16() == 0x0807);
        TEST_EXPECT(Little.ReadFloat() == 1.0f && Little.ReadFloatBE() == 1.0f);
        TEST_EXPECT(Little.ReadInt16() == -257 && Little.IsAtEnd() && !Little.HasError());

        FBinaryReader Big(Bytes, sizeof(Bytes));
        TEST_EXPECT(Big.ReadUInt64BE() == 0x0102030405060708ull);

        FBinaryReader Wide(Bytes, sizeof(Bytes));
        TEST_EXPECT(Wide.ReadUInt64() == 0x0807060504030201ull && Wide.Tell() == 8 && Wide.GetRemaining() == 10);
    }

    TEST_SECTION(TEXT("A read past the end fails, and the error sticks for every read after it"));
    {
        const uint8 Bytes[] = { 0x10, 0x20, 0x30 };

        FBinaryReader Reader(Bytes, sizeof(Bytes));
        TEST_EXPECT(Reader.ReadUInt16() == 0x2010);
        TEST_EXPECT(Reader.ReadUInt32() == 0 && Reader.HasError());
        TEST_EXPECT(Reader.ReadUInt8() == 0 && Reader.GetRemaining() == 0 && Reader.IsAtEnd());
        TEST_EXPECT(Reader.ReadView(0) == nullptr && !Reader.Seek(0));

        uint8 Copy[2] = { 1, 1 };
        TEST_EXPECT(!Reader.ReadBytes(Copy, 2) && Copy[0] == 0 && Copy[1] == 0);

        FBinaryReader Checked(Bytes, sizeof(Bytes));
        Checked.Fail();
        TEST_EXPECT(Checked.HasError() && Checked.ReadUInt8() == 0);
    }

    TEST_SECTION(TEXT("Strings: counted, zero-terminated and length-prefixed"));
    {
        const uint8 Bytes[] =
        {
            'a', 'b', 0, 'x',                   // four bytes holding "ab"
            'n', 'a', 'm', 'e', 0,              // "name" and its terminator
            3, 0, 0, 0, 'd', 'x', 'r',          // "dxr" after its 32-bit length
            'o', 'p', 'e', 'n',                 // no terminator
        };

        FBinaryReader Reader(Bytes, sizeof(Bytes));
        TEST_EXPECT(Reader.ReadString(4).Equals(TEXT("ab")) && Reader.Tell() == 4);
        TEST_EXPECT(Reader.ReadNullTerminatedString().Equals(TEXT("name")) && Reader.Tell() == 9);
        TEST_EXPECT(Reader.ReadLengthPrefixedString().Equals(TEXT("dxr")));
        TEST_EXPECT(Reader.ReadNullTerminatedString().IsEmpty() && Reader.HasError());

        FBinaryReader Limited(Bytes + 4, 5);
        TEST_EXPECT(Limited.ReadNullTerminatedString(3).IsEmpty() && Limited.HasError());
    }

    TEST_SECTION(TEXT("A sub-reader reads a span on its own, and seeking stays inside the data"));
    {
        const uint8 Bytes[] = { 1, 2, 3, 4, 5, 6 };

        FBinaryReader Reader(Bytes, sizeof(Bytes));
        Reader.Skip(1);

        FBinaryReader Span = Reader.ReadSubReader(3);
        TEST_EXPECT(Span.GetSize() == 3 && Span.ReadUInt8() == 2 && Reader.Tell() == 4);
        TEST_EXPECT(Span.ReadUInt32() == 0 && Span.HasError() && !Reader.HasError());

        TEST_EXPECT(Reader.Seek(6) && Reader.IsAtEnd() && !Reader.HasError());
        TEST_EXPECT(!Reader.Seek(7) && Reader.HasError());

        FBinaryReader Short(Bytes, sizeof(Bytes));
        FBinaryReader Missing = Short.ReadSubReader(7);
        TEST_EXPECT(Missing.HasError() && Short.HasError());

        FBinaryReader Empty;
        TEST_EXPECT(Empty.GetSize() == 0 && Empty.IsAtEnd() && Empty.ReadUInt8() == 0 && Empty.HasError());
    }

    TEST_END();
}
