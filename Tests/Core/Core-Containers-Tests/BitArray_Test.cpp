#include "BitArray_Test.h"

#if RUN_TBITARRAY_TEST || RUN_TSTATICBITARRAY_TEST
#include <Core/Containers/String.h>

#include "TestUtils.h"

// Renders a bit array as a string with the most-significant (highest index) bit first.
template<typename BitArrayType>
static FString MakeStringFromBitArray(const BitArrayType& BitArray)
{
    FString NewString;
    NewString.Reserve(BitArray.Size());

    for (int32 Index = BitArray.Size() - 1; Index >= 0; --Index)
    {
        NewString.Append((BitArray[Index] == true) ? '1' : '0');
    }

    return NewString;
}
#endif

#if RUN_TBITARRAY_TEST
#include <Core/Containers/BitArray.h>

#include <vector>

// Does an operation at random to a bit array and to a std::vector<bool>, and compares the two after each
template<typename IntegerType>
static bool TestBitOperations(uint32 Seed)
{
    FRandom                Random(Seed);
    TBitArray<IntegerType> Bits;
    std::vector<bool>      Oracle;
    for (int32 Step = 0; Step < 4000; ++Step)
    {
        const int32 Size      = static_cast<int32>(Oracle.size());
        const int32 Operation = static_cast<int32>(Random.RandInt(0, 11));
        const bool  bValue    = Random.RandBool();
        const int32 At        = static_cast<int32>(Random.RandInt(0, Size));
        const int32 Shift     = Random.RandBool() ? At : static_cast<int32>(Random.RandInt(0, 3)) * TBitArray<IntegerType>::NumBitsPerInteger();
        if (Operation == 0 || Size == 0)
        {
            Bits.Add(bValue);
            Oracle.push_back(bValue);
        }
        else if (Operation <= 2)
        {
            Bits.Insert(At, bValue);
            Oracle.insert(Oracle.begin() + At, bValue);
        }
        else if (Operation == 3 && At < Size)
        {
            Bits.Remove(At);
            Oracle.erase(Oracle.begin() + At);
        }
        else if (Operation == 4)
        {
            const int32 NewSize = static_cast<int32>(Random.RandInt(0, 200));
            Bits.Resize(NewSize);
            Oracle.resize(NewSize);
        }
        else if (Operation == 5)
        {
            Bits.BitwiseNot();
            Oracle.flip();
        }
        else if (Operation == 6)
        {
            Bits <<= Shift;
            Oracle.insert(Oracle.begin(), Shift, false);
            Oracle.resize(Size);
        }
        else if (Operation == 7)
        {
            Bits >>= Shift;
            Oracle.insert(Oracle.end(), Shift, false);
            Oracle.erase(Oracle.begin(), Oracle.begin() + Shift);
        }
        else if (Operation == 8)
        {
            Bits.Shrink();
        }
        else if (Operation <= 11)
        {
            // Another array of a size of its own, where the operation covers the integers both have
            const TBitArray<IntegerType> Other(static_cast<int32>(Random.RandInt(1, 200)), true);
            const int32 NumPerInteger = TBitArray<IntegerType>::NumBitsPerInteger();
            const int32 NumCovered    = Math::Min(Bits.IntegerSize(), Other.IntegerSize()) * NumPerInteger;
            for (int32 Index = 0; Index < Math::Min(Size, NumCovered); ++Index)
            {
                const bool bOther = Index < Other.Size();
                Oracle[Index] = Operation == 9 ? Oracle[Index] && bOther : (Operation == 10 ? Oracle[Index] || bOther : Oracle[Index] != bOther);
            }

            if (Operation == 9)
            {
                Bits &= Other;
            }
            else if (Operation == 10)
            {
                Bits |= Other;
            }
            else
            {
                Bits ^= Other;
            }
        }

        int32 NumSet = 0;
        int32 First  = 0;
        int32 Last   = 0;
        bool  bSame  = Bits.Size() == static_cast<int32>(Oracle.size());
        for (int32 Index = 0; bSame && Index < Bits.Size(); ++Index)
        {
            const bool bSet = Oracle[Index];
            bSame   = (Bits[Index] == true) == bSet;
            First   = bSet && NumSet == 0 ? Index : First;
            Last    = bSet ? Index : Last;
            NumSet += bSet ? 1 : 0;
        }

        if (!bSame || Bits.CountAssignedBits() != NumSet || Bits.LeastSignificant() != First || Bits.MostSignificant() != Last)
        {
            LOG_ERROR("[FAIL] %d-bit integers differ after operation %d at step %d", static_cast<int32>(TBitArray<IntegerType>::NumBitsPerInteger()), Operation, Step);
            return false;
        }
    }

    return true;
}

// Goes over an array of 11 bits, those at 1, 4 and 9 set, from its first bit and from its last, then sets others through its iterator
template<typename ArrayType>
static bool IteratesOverItsBits()
{
    ArrayType Bits = { false, true, false, false, true, false, false, false, false, true, false };
    const ArrayType& ConstBits = Bits;

    int32 Index = 0;
    bool  bSame = true;
    for (const bool bBit : ConstBits)
    {
        bSame = bSame && bBit == (Index == 1 || Index == 4 || Index == 9);
        ++Index;
    }

    bSame = bSame && Index == 11;
    for (typename ArrayType::ReverseConstIteratorType Iterator = ConstBits.ConstReverseIterator(); Index > 0; ++Iterator)
    {
        --Index;
        bSame = bSame && static_cast<bool>(*Iterator) == (Index == 1 || Index == 4 || Index == 9);
    }

    for (typename ArrayType::IteratorType Iterator = Bits.begin(); Iterator != Bits.end(); ++Iterator)
    {
        *Iterator = !static_cast<bool>(*Iterator);
    }

    return bSame && Bits.CountAssignedBits() == 8 && !Bits[1] && !Bits[4] && !Bits[9];
}

bool TBitArray_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Empty / IsEmpty / Size"));
    {
        TBitArray<uint8> Bits;
        TEST_EXPECT(Bits.IsEmpty());
        TEST_EXPECT_EQ(Bits.Size(), 0);
        TEST_EXPECT(Bits.HasNoBitSet());
        TEST_EXPECT(!Bits.HasAnyBitSet());
    }

    TEST_SECTION(TEXT("Add / AssignBit / operator[] read"));
    {
        TBitArray<uint8> Bits;
        Bits.Add(true);
        Bits.Add(false);
        Bits.Add(true);
        
        TEST_EXPECT_EQ(Bits.Size(), 3);
        TEST_EXPECT(Bits[0] == true);
        TEST_EXPECT(Bits[1] == false);
        TEST_EXPECT(Bits[2] == true);

        Bits.AssignBit(1, true);
        TEST_EXPECT(Bits[1] == true);
    }

    TEST_SECTION(TEXT("FlipBit"));
    {
        TBitArray<uint8> Bits(4, false);
        Bits.FlipBit(2);
        TEST_EXPECT(Bits[2] == true);
        Bits.FlipBit(2);
        TEST_EXPECT(Bits[2] == false);
    }

    TEST_SECTION(TEXT("CountAssignedBits / HasAnyBitSet / HasNoBitSet"));
    {
        TBitArray<uint8> Bits(8, false);
        TEST_EXPECT_EQ(Bits.CountAssignedBits(), 0);
        TEST_EXPECT(Bits.HasNoBitSet());

        Bits.AssignBit(0, true);
        Bits.AssignBit(3, true);
        Bits.AssignBit(7, true);

        TEST_EXPECT_EQ(Bits.CountAssignedBits(), 3);
        TEST_EXPECT(Bits.HasAnyBitSet());

        // The integers they're counted in: none, all, and the first and last alone
        TEST_EXPECT(::Bits::CountAssignedBits<uint8>(0) == 0 && ::Bits::CountAssignedBits<uint8>(0xFF) == 8 && ::Bits::CountAssignedBits<uint16>(0x8001) == 2);
        TEST_EXPECT(::Bits::CountAssignedBits<uint32>(0x80000001u) == 2 && ::Bits::CountAssignedBits<uint64>(~0ull) == 64 && ::Bits::CountAssignedBits<uint64>(0x8000000000000001ull) == 2);
    }

    TEST_SECTION(TEXT("MostSignificant / LeastSignificant"));
    {
        TBitArray<uint8> Bits(8, false);
        Bits.AssignBit(2, true);
        Bits.AssignBit(5, true);
        TEST_EXPECT_EQ(Bits.LeastSignificant(), 2);
        TEST_EXPECT_EQ(Bits.MostSignificant(), 5);
    }

    TEST_SECTION(TEXT("Reset clears all bits"));
    {
        TBitArray<uint8> Bits(8, true);
        TEST_EXPECT(Bits.HasAnyBitSet());
        Bits.Reset();
        TEST_EXPECT(Bits.HasNoBitSet());
    }

    TEST_SECTION(TEXT("Copy construction / operator== / operator!="));
    {
        TBitArray<uint8> First(9, true);
        TBitArray<uint8> Second(First);
        TEST_EXPECT(First == Second);

        Second.AssignBit(0, false);
        TEST_EXPECT(First != Second);
    }

    TEST_SECTION(TEXT("Bitwise And / Or / Xor / Not"));
    {
        TBitArray<uint8> First  = { true, true, false, false };
        TBitArray<uint8> Second = { true, false, true, false };

        TBitArray<uint8> AndResult(First);
        AndResult.BitwiseAnd(Second);
        TEST_EXPECT(AndResult[0] == true);
        TEST_EXPECT(AndResult[1] == false);
        TEST_EXPECT(AndResult[2] == false);

        TBitArray<uint8> OrResult(First);
        OrResult.BitwiseOr(Second);
        TEST_EXPECT(OrResult[0] == true);
        TEST_EXPECT(OrResult[1] == true);
        TEST_EXPECT(OrResult[2] == true);
        TEST_EXPECT(OrResult[3] == false);

        TBitArray<uint8> XorResult(First);
        XorResult.BitwiseXor(Second);
        TEST_EXPECT(XorResult[0] == false);
        TEST_EXPECT(XorResult[1] == true);
        TEST_EXPECT(XorResult[2] == true);
        TEST_EXPECT(XorResult[3] == false);
    }

    TEST_SECTION(TEXT("Default int type metadata (Capacity/IntegerSize/CapacityInBytes)"));
    {
        TBitArray<uint8> Empty8;
        TEST_EXPECT_EQ(Empty8.Capacity(), 0);
        TEST_EXPECT_EQ(Empty8.IntegerSize(), 0);
        TEST_EXPECT_EQ(Empty8.CapacityInBytes(), 0);

        TBitArray Bits(8, true);
        TEST_EXPECT_EQ(Bits.Size(), 8);
        TEST_EXPECT_EQ(Bits.Capacity(), 32);
        TEST_EXPECT_EQ(Bits.IntegerSize(), 1);
        TEST_EXPECT_EQ(Bits.CapacityInBytes(), 4);
        TEST_EXPECT(MakeStringFromBitArray(Bits) == TEXT("11111111"));
    }

    TEST_SECTION(TEXT("Construction (single integer / ptr+count / initializer-list)"));
    {
        TBitArray<uint8> FromInt(uint8(0b01010101));
        TEST_EXPECT_EQ(FromInt.Size(), 8);
        TEST_EXPECT(MakeStringFromBitArray(FromInt) == TEXT("01010101"));

        const uint8 Bytes[] = { 0b01010101, 0b01010101 };
        TBitArray<uint8> FromPtr(Bytes, ARRAY_COUNT(Bytes));
        TEST_EXPECT_EQ(FromPtr.Size(), 16);
        TEST_EXPECT(MakeStringFromBitArray(FromPtr) == TEXT("0101010101010101"));

        TBitArray FromList = { false, true, false, true };
        TEST_EXPECT_EQ(FromList.Size(), 4);
        TEST_EXPECT(MakeStringFromBitArray(FromList) == TEXT("1010"));
    }

    TEST_SECTION(TEXT("Move construction empties the source"));
    {
        TBitArray<uint8> Source(9, true);
        TBitArray<uint8> Moved(::Move(Source));
        TEST_EXPECT_EQ(Source.Size(), 0);
        TEST_EXPECT_EQ(Moved.Size(), 9);
        TEST_EXPECT(MakeStringFromBitArray(Moved) == TEXT("111111111"));
        TEST_EXPECT(Source != Moved);
    }

    TEST_SECTION(TEXT("Move assignment takes the source's size, to an empty array and to one of another size"));
    {
        TBitArray<uint8> Empty;
        TBitArray<uint8> Source(9, true);
        Empty = ::Move(Source);
        TEST_EXPECT_EQ(Source.Size(), 0);
        TEST_EXPECT_EQ(Empty.Size(), 9);
        TEST_EXPECT(MakeStringFromBitArray(Empty) == TEXT("111111111"));

        TBitArray<uint8> Larger(100, false);
        Larger = ::Move(Empty);
        TEST_EXPECT_EQ(Larger.Size(), 9);
        TEST_EXPECT(MakeStringFromBitArray(Larger) == TEXT("111111111"));

        Larger.Add(false);
        TEST_EXPECT(MakeStringFromBitArray(Larger) == TEXT("0111111111"));
    }

    TEST_SECTION(TEXT("Copy assignment takes the source's size, to an empty array, a smaller one and a larger one"));
    {
        const TBitArray<uint8> Source(1000, true);
        TBitArray<uint8> Empty;
        Empty = Source;
        TEST_EXPECT_EQ(Empty.Size(), 1000);
        TEST_EXPECT(MakeStringFromBitArray(Empty) == MakeStringFromBitArray(Source));

        TBitArray<uint8> Smaller(3, false);
        Smaller = Source;
        TEST_EXPECT_EQ(Smaller.Size(), 1000);
        TEST_EXPECT(MakeStringFromBitArray(Smaller) == MakeStringFromBitArray(Source));

        const TBitArray<uint8> Few(3, true);
        Smaller = Few;
        TEST_EXPECT_EQ(Smaller.Size(), 3);
        TEST_EXPECT(MakeStringFromBitArray(Smaller) == TEXT("111"));
        TEST_EXPECT_EQ(Source.Size(), 1000);

        Smaller = TBitArray<uint8>();
        TEST_EXPECT(Smaller.IsEmpty());
        Empty = Smaller;
        TEST_EXPECT(Empty.IsEmpty());
    }

    TEST_SECTION(TEXT("operator~ (bitwise not)"));
    {
        TBitArray<uint8> Bits = { false, true, false, true };
        TEST_EXPECT(MakeStringFromBitArray(Bits) == TEXT("1010"));

        Bits = ~Bits;
        TEST_EXPECT(MakeStringFromBitArray(Bits) == TEXT("0101"));
    }

    TEST_SECTION(TEXT("Insert shifts bits up"));
    {
        constexpr int32 BitCount = 18;
        TBitArray<uint8> Bits(BitCount, false);
        for (int32 Index = 0; Index < BitCount; ++Index)
        {
            Bits.Insert(3, true);
        }

        TEST_EXPECT(MakeStringFromBitArray(Bits) == TEXT("000000000000000111111111111111111000"));
    }

    TEST_SECTION(TEXT("Remove shifts bits down"));
    {
        constexpr int32 BitCount = 18;
        TBitArray<uint8> Bits(BitCount, false);
        for (int32 Index = 0; Index < BitCount; ++Index)
        {
            if (Index % 2 == 0)
            {
                Bits.FlipBit(Index);
            }
        }

        TEST_EXPECT(MakeStringFromBitArray(Bits) == TEXT("010101010101010101"));

        while (Bits.Size() > 3)
        {
            Bits.Remove(3);
        }

        TEST_EXPECT(MakeStringFromBitArray(Bits) == TEXT("101"));
    }

    TEST_SECTION(TEXT("BitshiftLeft / BitshiftRight (zero shift is a no-op, size preserved)"));
    {
        TBitArray<uint8> Bits = { true, false, true, true };
        TBitArray<uint8> Copy(Bits);

        Bits.BitshiftLeft(0);
        TEST_EXPECT(Bits == Copy);
        
        Bits.BitshiftRight(0);
        TEST_EXPECT(Bits == Copy);

        Bits.BitshiftLeft(2);
        TEST_EXPECT_EQ(Bits.Size(), 4);

        Bits.BitshiftRight(2);
        TEST_EXPECT_EQ(Bits.Size(), 4);
    }

    TEST_SECTION(TEXT("Iterated over from either end, and written through an iterator"));
    {
        TEST_EXPECT((IteratesOverItsBits<TBitArray<uint8>>()) && (IteratesOverItsBits<TBitArray<uint32>>()));
    }

    TEST_SECTION(TEXT("Every operation, step by step against std::vector<bool>"));
    {
        TEST_EXPECT(TestBitOperations<uint8>(1) && TestBitOperations<uint16>(2) && TestBitOperations<uint32>(3) && TestBitOperations<uint64>(4));
    }

    TEST_SECTION(TEXT("Equal goes by the bits, whatever's allocated and whatever integers hold them"));
    {
        const TBitArray<uint8> Four = { true, false, true, false };
        const TBitArray<uint8> Five = { true, false, true, false, false };
        TEST_EXPECT(Four != Five && Four == TBitArray<uint32>({ true, false, true, false }) && Four != TBitArray<uint32>({ true, false, true, true }));

        TBitArray<uint8> Reserved(Four);
        Reserved.Reserve(100);
        TEST_EXPECT(Reserved == Four && Four == Reserved);
        Reserved.Shrink();
        TEST_EXPECT(Reserved == Four && Reserved.IntegerSize() == 1);
    }

    TEST_SECTION(TEXT("TBitArray reallocation stress (seeded size sweep vs std::vector<bool>)"));
    {
        STRESS_SWEEP(TargetSize, Seed, Stress::DefaultSeedCount)
        {
            FRandom           Random(Seed);
            TBitArray<uint8>  Bits;
            std::vector<bool> Oracle;

            // Grow bit-by-bit so storage reallocates repeatedly across the boundary sizes.
            for (int32 Step = 0; Step < TargetSize; ++Step)
            {
                const bool bValue = Random.RandBool();
                Bits.Add(bValue);
                Oracle.push_back(bValue);
            }

            // Random flips to stress the bit addressing inside the (possibly reallocated) storage.
            for (int32 Step = 0; (Step < TargetSize) && !Oracle.empty(); ++Step)
            {
                if (Random.RandBool())
                {
                    const int32 At = static_cast<int32>(Random.RandInt(0, static_cast<int64>(Oracle.size()) - 1));
                    Bits.FlipBit(At);
                    Oracle[At] = !Oracle[At];
                }
            }

            bool  bMatches = (Bits.Size() == static_cast<int32>(Oracle.size()));
            int32 SetCount = 0;
            for (int32 Index = 0; bMatches && (Index < Bits.Size()); ++Index)
            {
                const bool bLhs = (Bits[Index] == true);
                const bool bRhs = Oracle[Index];
                bMatches = (bLhs == bRhs);
                if (bRhs)
                {
                    ++SetCount;
                }
            }

            bMatches = bMatches && (Bits.CountAssignedBits() == SetCount);
            if (!bMatches)
            {
                LOG_ERROR("[STRESS FAIL] TBitArray seed=%u size=%d", Seed, TargetSize);
            }

            TEST_EXPECT(bMatches);
        }
    }

    TEST_END();
}
#endif

#if RUN_TSTATICBITARRAY_TEST
#include <Core/Containers/StaticBitArray.h>

bool TStaticBitArray_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Default / Size / all clear"));
    {
        TStaticBitArray<16, uint8> Bits;
        TEST_EXPECT_EQ(Bits.Size(), 16);
        TEST_EXPECT(Bits.HasNoBitSet());
        TEST_EXPECT_EQ(Bits.CountAssignedBits(), 0);
    }

    TEST_SECTION(TEXT("Bits past the end stay clear, and more values than fit are left out"));
    {
        const TStaticBitArray<11, uint8> None;
        const TStaticBitArray<11, uint8> All(11, true);
        const TStaticBitArray<11, uint8> TooMany(40, true);
        TEST_EXPECT(~None == All && (~None).CountAssignedBits() == 11 && ~~All == All && TooMany == All);
        TEST_EXPECT((All << 3).CountAssignedBits() == 8 && (All << 3).MostSignificant() == 10 && ((All << 3) >> 3).CountAssignedBits() == 8);

        const uint8 Bytes[] = { 0xff, 0xff, 0xff, 0xff };
        TEST_EXPECT((TStaticBitArray<11, uint8>(Bytes, 4)) == All);

        const TStaticBitArray<4, uint8> Listed = { true, true, true, true, true, true };
        TEST_EXPECT(Listed.CountAssignedBits() == 4);

        TEST_EXPECT((IteratesOverItsBits<TStaticBitArray<11, uint8>>()));

        // Steps the compiler can't see, as it folds a shift by a whole integer to something else than the processor gives
        volatile int32 OneInteger  = 32;
        volatile int32 TwoIntegers = 64;

        TStaticBitArray<96, uint32> Wide;
        Wide.AssignBit(1, true);

        const TStaticBitArray<96, uint32> Left  = Wide << OneInteger;
        const TStaticBitArray<96, uint32> Right = (Wide << TwoIntegers) >> OneInteger;
        TEST_EXPECT(Left.LeastSignificant() == 33 && Left.CountAssignedBits() == 1 && Right.LeastSignificant() == 33 && Right.CountAssignedBits() == 1);
    }

    TEST_SECTION(TEXT("constexpr metadata (Size/Capacity/IntegerSize/CapacityInBytes)"));
    {
        constexpr TStaticBitArray<11, uint8> Bits8;
        static_assert(Bits8.Size() == 11);
        static_assert(Bits8.Capacity() == 16);
        static_assert(Bits8.IntegerSize() == 2);
        static_assert(Bits8.CapacityInBytes() == 2);

        constexpr TStaticBitArray<18, uint32> Bits32;
        static_assert(Bits32.Size() == 18);
        static_assert(Bits32.Capacity() == 32);
        static_assert(Bits32.IntegerSize() == 1);
        static_assert(Bits32.CapacityInBytes() == 4);
        TEST_EXPECT(MakeStringFromBitArray(Bits8) == TEXT("00000000000"));
    }

    TEST_SECTION(TEXT("Construction (count+value / single integer / ptr+count / initializer-list)"));
    {
        constexpr TStaticBitArray<9, uint8> CountValue(8, true);
        static_assert(CountValue.Size() == 9);
        TEST_EXPECT(MakeStringFromBitArray(CountValue) == TEXT("011111111"));

        constexpr TStaticBitArray<8, uint8> FromInt(uint8(0b01010101));
        TEST_EXPECT(MakeStringFromBitArray(FromInt) == TEXT("01010101"));

        constexpr const uint8 Bytes[] = { 0b01010101, 0b01010101 };
        constexpr TStaticBitArray<14, uint8> FromPtr(Bytes, ARRAY_COUNT(Bytes));
        static_assert(FromPtr.Size() == 14);
        TEST_EXPECT(MakeStringFromBitArray(FromPtr) == TEXT("01010101010101"));

        constexpr TStaticBitArray<8> FromList = { false, true, false, true };
        static_assert(FromList.Size() == 8);
        TEST_EXPECT(MakeStringFromBitArray(FromList) == TEXT("00001010"));
    }

    TEST_SECTION(TEXT("Copy / move construction (move keeps source intact)"));
    {
        constexpr TStaticBitArray<9, uint8> Source(9, true);
        constexpr TStaticBitArray<9, uint8> Copy(Source);
        static_assert((Source == Copy) == true);

        constexpr TStaticBitArray<9, uint8> Moved(::Move(Source));
        static_assert(Moved.Size() == 9);

        TEST_EXPECT(MakeStringFromBitArray(Source) == TEXT("111111111"));
        TEST_EXPECT(MakeStringFromBitArray(Moved) == TEXT("111111111"));
    }

    TEST_SECTION(TEXT("BitshiftLeft / BitshiftRight (zero shift no-op, size preserved)"));
    {
        TStaticBitArray<8, uint8> Bits = { true, false, true, true, false, false, false, false };
        TStaticBitArray<8, uint8> Copy(Bits);

        Bits.BitshiftLeft(0);
        TEST_EXPECT(Bits == Copy);
        
        Bits.BitshiftRight(0);
        TEST_EXPECT(Bits == Copy);

        Bits.BitshiftLeft(2);
        TEST_EXPECT_EQ(Bits.Size(), 8);
        
        Bits.BitshiftRight(2);
        TEST_EXPECT_EQ(Bits.Size(), 8);
    }

    TEST_SECTION(TEXT("AssignBit / operator[] / FlipBit"));
    {
        TStaticBitArray<16, uint8> Bits;
        Bits.AssignBit(0, true);
        Bits.AssignBit(15, true);

        TEST_EXPECT(Bits[0] == true);
        TEST_EXPECT(Bits[15] == true);
        TEST_EXPECT(Bits[1] == false);
        TEST_EXPECT_EQ(Bits.CountAssignedBits(), 2);

        Bits.FlipBit(0);
        TEST_EXPECT(Bits[0] == false);
    }

    TEST_SECTION(TEXT("MostSignificant / LeastSignificant / HasAnyBitSet"));
    {
        TStaticBitArray<16, uint8> Bits;
        Bits.AssignBit(3, true);
        Bits.AssignBit(10, true);

        TEST_EXPECT(Bits.HasAnyBitSet());
        TEST_EXPECT_EQ(Bits.LeastSignificant(), 3);
        TEST_EXPECT_EQ(Bits.MostSignificant(), 10);
    }

    TEST_SECTION(TEXT("Initializer-list construction / operator== / operator!="));
    {
        TStaticBitArray<4, uint8> First  = { true, false, true, false };
        TStaticBitArray<4, uint8> Second = { true, false, true, false };
        TStaticBitArray<4, uint8> Third  = { true, true, true, false };

        TEST_EXPECT(First == Second);
        TEST_EXPECT(First != Third);
    }

    TEST_SECTION(TEXT("Bitwise operators"));
    {
        TStaticBitArray<4, uint8> First     = { true, true, false, false };
        TStaticBitArray<4, uint8> Second    = { true, false, true, false };
        TStaticBitArray<4, uint8> AndResult = First & Second;

        TEST_EXPECT(AndResult[0] == true);
        TEST_EXPECT(AndResult[1] == false);

        TStaticBitArray<4, uint8> OrResult = First | Second;
        TEST_EXPECT(OrResult[2] == true);

        TStaticBitArray<4, uint8> XorResult = First ^ Second;
        TEST_EXPECT(XorResult[1] == true);
        TEST_EXPECT(XorResult[0] == false);
    }

    TEST_SECTION(TEXT("Reset"));
    {
        TStaticBitArray<8, uint8> Bits = { true, true, true, true, true, true, true, true };
        TEST_EXPECT(Bits.HasAnyBitSet());

        Bits.Reset();
        TEST_EXPECT(Bits.HasNoBitSet());
    }

    TEST_END();
}
#endif
