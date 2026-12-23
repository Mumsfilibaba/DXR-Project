#include "BinaryReaderTests.h"

#include <Core/Misc/BinaryReader.h>
#include <Core/Misc/ByteOrder.h>
#include <Core/Templates/Bits.h>
#include <Core/Templates/TypeTraits.h>

#include "TestCommon/TestMacros.h"

// Out of line and widened, so an optimised build reads the bytes as it runs, instead of working the result out as it compiles
template<typename T>
static NOINLINE int64 ReadSignedLittle(const uint8* Bytes)
{
    return ByteOrder::ReadLittleEndian<T>(Bytes);
}

template<typename T>
static NOINLINE int64 ReadSignedBig(const uint8* Bytes)
{
    return ByteOrder::ReadBigEndian<T>(Bytes);
}

template<typename T>
static NOINLINE int64 ReadCastBig(const uint8* Bytes)
{
    return static_cast<T>(ByteOrder::ReadBigEndian<typename TMakeUnsigned<T>::Type>(Bytes));
}

static NOINLINE double ReadDoubleBig(const uint8* Bytes)
{
    return ByteOrder::ReadBigEndian<double>(Bytes);
}

bool BinaryReader_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Negative values keep their sign in either byte order, read as they are or cast from unsigned ones"));
    {
        const uint8 Bytes[] = { 0x00, 0xFF, 0xFE, 0xFD, 0xFC, 0xFB, 0xFA, 0xF9, 0xF8 };
        TEST_EXPECT(ReadSignedBig<int8>(Bytes + 1) == -1 && ReadSignedBig<int16>(Bytes + 1) == -2 && ReadSignedBig<int32>(Bytes + 1) == -66052);
        TEST_EXPECT(ReadSignedBig<int64>(Bytes + 1) == -283686952306184ll && ReadCastBig<int64>(Bytes + 1) == -283686952306184ll);
        TEST_EXPECT(ReadCastBig<int8>(Bytes + 1) == -1 && ReadCastBig<int16>(Bytes + 1) == -2 && ReadCastBig<int32>(Bytes + 1) == -66052);
        TEST_EXPECT(ReadSignedBig<uint16>(Bytes + 1) == 0xFFFE && ReadSignedBig<uint32>(Bytes + 1) == 0xFFFEFDFCll);
        TEST_EXPECT(ReadSignedLittle<int16>(Bytes + 1) == -257 && ReadSignedLittle<int32>(Bytes + 1) == -50462977 && ReadSignedLittle<uint16>(Bytes + 1) == 0xFEFF);

        const uint8 Number[] = { 0xBF, 0xF8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
        TEST_EXPECT(ReadDoubleBig(Number) == -1.5);
    }

    TEST_SECTION(TEXT("Values are read from bytes at any alignment, and the lowest bits of one widened with their sign"));
    {
        const uint8 Bytes[] = { 0xFF, 0x81, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x88 };
        TEST_EXPECT(ByteOrder::ReadLittleEndian<uint16>(Bytes + 1) == 0x0281 && ByteOrder::ReadBigEndian<uint16>(Bytes + 1) == 0x8102);
        TEST_EXPECT(ByteOrder::ReadLittleEndian<uint32>(Bytes + 1) == 0x04030281 && ByteOrder::ReadBigEndian<uint32>(Bytes + 1) == 0x81020304);
        TEST_EXPECT(ByteOrder::ReadLittleEndian<uint64>(Bytes + 1) == 0x8807060504030281ull && ByteOrder::ReadBigEndian<uint64>(Bytes + 1) == 0x8102030405060788ull);
        TEST_EXPECT(ByteOrder::ReadBigEndian<int16>(Bytes + 1) == -32510 && ByteOrder::ReadBigEndian<uint8>(Bytes + 8) == 0x88);

        const uint8 Numbers[] = { 0x00, 0x3F, 0x80, 0x00, 0x00, 0x00, 0x00, 0x80, 0xBF };
        TEST_EXPECT(ByteOrder::ReadBigEndian<float>(Numbers + 1) == 1.0f && ByteOrder::ReadLittleEndian<float>(Numbers + 5) == -1.0f);

        TEST_EXPECT(Bits::SignExtend(0x1Fu, 5) == -1 && Bits::SignExtend(0x0Fu, 5) == 15 && Bits::SignExtend(0xFFF0u, 5) == -16);
        TEST_EXPECT(Bits::SignExtend(1u, 1) == -1 && Bits::SignExtend(0x80000000u, 32) == -2147483647 - 1);
    }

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
