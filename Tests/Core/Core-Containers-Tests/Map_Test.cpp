#include "Map_Test.h"

#if RUN_TMAP_TEST
#include "TestUtils.h"

#include <Core/Containers/Map.h>
#include <Core/Containers/String.h>

#include <map>

bool TMap_Test()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Add / Size / Find / Contains"));
    {
        TMap<int32, int32> Map;
        TEST_EXPECT_EQ(Map.Size(), 0);

        Map.Add(1, 100);
        Map.Add(2, 200);
        Map.Add(3, 300);
        
        TEST_EXPECT_EQ(Map.Size(), 3);

        const int32* Found = Map.Find(2);
        TEST_EXPECT(Found != nullptr);

        if (Found)
        {
            TEST_EXPECT_EQ(*Found, 200);
        }

        TEST_EXPECT(Map.Find(42) == nullptr);
        TEST_EXPECT(Map.Contains(1));
        TEST_EXPECT(!Map.Contains(99));
    }

    TEST_SECTION(TEXT("operator[] update / insert default"));
    {
        TMap<int32, int32> Map;
        Map.Add(2, 200);
        Map[2] = 250;

        TEST_EXPECT_EQ(Map[2], 250);

        const int32 Inserted = Map[10];
        TEST_EXPECT_EQ(Inserted, 0);
        TEST_EXPECT(Map.Contains(10));
    }

    TEST_SECTION(TEXT("Add(Key) reference / RemoveKey"));
    {
        TMap<int32, int32> Map;
        Map.Add(1, 1);
        Map.Add(1) = 111;

        TEST_EXPECT_EQ(Map[1], 111);

        TEST_EXPECT(Map.RemoveKey(1));
        TEST_EXPECT(!Map.Contains(1));
        TEST_EXPECT(!Map.RemoveKey(1));
    }

    TEST_SECTION(TEXT("Growth / rehash (1000 entries) / Clear"));
    {
        TMap<int32, int32> Big;
        for (int32 Index = 0; Index < 1000; ++Index)
        {
            Big.Add(Index, Index * 2);
        }

        TEST_EXPECT_EQ(Big.Size(), 1000);

        bool bAllFound = true;
        for (int32 Index = 0; Index < 1000; ++Index)
        {
            const int32* Value = Big.Find(Index);
            bAllFound = bAllFound && (Value != nullptr) && (*Value == Index * 2);
        }

        TEST_EXPECT(bAllFound);

        Big.Clear();
        TEST_EXPECT_EQ(Big.Size(), 0);
    }

    TEST_SECTION(TEXT("FString keys (non-trivial key hashing)"));
    {
        TMap<FString, int32> StringMap;
        StringMap.Add(FString(TEXT("one")), 1);
        StringMap.Add(FString(TEXT("two")), 2);

        TEST_EXPECT(StringMap.Contains(FString(TEXT("one"))));

        const int32* OneValue = StringMap.Find(FString(TEXT("one")));
        TEST_EXPECT(OneValue != nullptr && *OneValue == 1);
    }

    TEST_SECTION(TEXT("Emplace / Append / FindOrAdd / Remove"));
    {
        TMap<int32, int32> Map;
        Map.Emplace(1, 10);
        Map.Emplace(2); // default-constructed value

        TEST_EXPECT_EQ(Map[1], 10);
        TEST_EXPECT_EQ(Map[2], 0);

        int32& Ref = Map.FindOrAdd(3); // inserts a default then returns a reference
        Ref = 30;

        TEST_EXPECT_EQ(Map[3], 30);
        TEST_EXPECT_EQ(Map.FindOrAdd(3), 30); // existing key keeps its value
        TEST_EXPECT(Map.FindOrAdd(3, 5) == 30 && Map[3] == 30 && Map.FindOrAdd(6, 60) == 60 && Map[6] == 60);

        TMap<int32, int32> Other;
        Other.Add(4, 40);
        Other.Add(5, 50);
        Map.Append(Other);

        TEST_EXPECT(Map.Contains(4) && Map.Contains(5));

        Map.Remove(1);
        TEST_EXPECT(!Map.Contains(1));
    }

    TEST_SECTION(TEXT("GetKeys / GetValues / Foreach / iterators"));
    {
        TMap<int32, int32> Map;
        for (int32 Index = 1; Index <= 5; ++Index)
        {
            Map.Add(Index, Index * 10);
        }

        TArray<int32> Keys   = Map.GetKeys();
        TArray<int32> Values = Map.GetValues();

        TEST_EXPECT_EQ(Keys.Size(), 5);
        TEST_EXPECT_EQ(Values.Size(), 5);

        int32 KeySum   = 0;
        int32 ValueSum = 0;

        Map.Foreach([&](const int32& Key, int32& Value)
        {
            KeySum += Key;
            ValueSum += Value;
        });

        TEST_EXPECT_EQ(KeySum, 15);
        TEST_EXPECT_EQ(ValueSum, 150);

        int32 IterValueSum = 0;
        for (auto It = Map.CreateIterator(); !It.IsEnd(); ++It)
        {
            IterValueSum += It.GetValue();
        }

        TEST_EXPECT_EQ(IterValueSum, 150);

        int32 RangeKeySum = 0;
        for (const TPair<const int32&, int32&>& Pair : Map)
        {
            RangeKeySum += Pair.First;
        }

        TEST_EXPECT_EQ(RangeKeySum, 15);
    }

    TEST_SECTION(TEXT("operator== / operator!= / copy / move / assignment"));
    {
        TMap<int32, int32> First;
        First.Add(1, 1);
        First.Add(2, 2);

        TMap<int32, int32> Second(First);
        TEST_EXPECT(First == Second);

        Second.Add(3, 3);
        TEST_EXPECT(First != Second);

        TMap<int32, int32> Third;
        Third = First;
        TEST_EXPECT(Third == First);

        TMap<int32, int32> Fourth = ::Move(Third);
        TEST_EXPECT(Fourth == First);
    }

    TEST_SECTION(TEXT("Count / RemoveKey(out) / Reserve / Rehash / load factor"));
    {
        TMap<int32, int32> Map;
        Map.Add(1, 100);

        TEST_EXPECT_EQ(Map.Count(1), 1);
        TEST_EXPECT_EQ(Map.Count(2), 0);

        int32 Removed = -1;
        TEST_EXPECT(Map.RemoveKey(1, &Removed));
        TEST_EXPECT_EQ(Removed, 100);
        TEST_EXPECT(!Map.RemoveKey(1, &Removed));

        Map.Reserve(256);
        TEST_EXPECT(Map.BucketCount() >= 1);

        Map.Add(5, 5);
        Map.Rehash(512);

        TEST_EXPECT(Map.LoadFactor() <= Map.MaxLoadFactor());
        TEST_EXPECT(Map.Contains(5));
    }

    TEST_SECTION(TEXT("Reserve keeps Find pointers until rehash"));
    {
        TMap<int32, int32> Map;
        Map.Reserve(256);
        for (int32 Index = 0; Index < 32; ++Index)
        {
            Map.Add(Index, Index);
        }

        int32* Pointer = Map.Find(7);
        TEST_EXPECT(Pointer != nullptr);

        for (int32 Index = 32; Index < 64; ++Index)
        {
            Map.Add(Index, Index);
        }

        TEST_EXPECT(Map.Find(7) == Pointer);
        TEST_EXPECT(*Pointer == 7);
    }

    TEST_SECTION(TEXT("Iterator decrement from end"));
    {
        TMap<int32, int32> Map;
        Map.Add(1, 10);
        Map.Add(2, 20);
        Map.Add(3, 30);

        int32 Sum = 0;
        auto It = Map.end();
        --It;
        TEST_EXPECT(!It.IsEnd());
        Sum += It.GetValue();
        --It;
        Sum += It.GetValue();
        --It;
        Sum += It.GetValue();
        TEST_EXPECT_EQ(Sum, 60);
    }

    TEST_SECTION(TEXT("TMap rehash stress (FInstanced values, seeded size sweep vs std::map)"));
    {
        FInstanced::Reset();
        STRESS_SWEEP(TargetSize, Seed, Stress::DefaultSeedCount)
        {
            FRandom                 Random(Seed);
            TMap<int32, FInstanced> Map;
            std::map<int32, int32>  Oracle;

            for (int32 Step = 0; Step < TargetSize; ++Step)
            {
                const int32 Key = static_cast<int32>(Random.RandInt(0, (TargetSize * 2) + 1));
                Map.Add(Key, FInstanced(Key));
                Oracle[Key] = Key;
            }

            if (TargetSize > 16)
            {
                Map.Reserve(TargetSize * 2);
            }

            bool bMatches = (Map.Size() == static_cast<int32>(Oracle.size()));
            for (auto It = Oracle.begin(); bMatches && (It != Oracle.end()); ++It)
            {
                const FInstanced* Value = Map.Find(It->first);
                bMatches = (Value != nullptr) && (Value->GetId() == It->second) && Value->IsPayloadValid();
            }

            if (!bMatches)
            {
                LOG_ERROR("[STRESS FAIL] TMap seed=%u size=%d", Seed, TargetSize);
            }

            TEST_EXPECT(bMatches);
            TEST_EXPECT(FInstanced::LiveCount() == Map.Size());

            // Remove roughly half the keys and re-verify both size and live count.
            const TArray<int32> RemainingKeys = Map.GetKeys();
            for (int32 Index = 0; Index < RemainingKeys.Size(); Index += 2)
            {
                const bool bRemoved = Map.RemoveKey(RemainingKeys[Index]);
                (void)bRemoved;
                Oracle.erase(RemainingKeys[Index]);
            }

            TEST_EXPECT(Map.Size() == static_cast<int32>(Oracle.size()));
            TEST_EXPECT(FInstanced::LiveCount() == Map.Size());
        }

        TEST_EXPECT(FInstanced::LiveCount() == 0);
    }

    TEST_SECTION(TEXT("TInlineMap stays inline then spills to the heap"));
    {
        TInlineMap<int32, int32, 4> Map;
        TEST_EXPECT(!Map.IsHeapAllocated());

        for (int32 Index = 0; Index < 4; ++Index)
        {
            Map.Add(Index, Index * 10);
        }

        TEST_EXPECT_EQ(Map.Size(), 4);
        TEST_EXPECT(!Map.IsHeapAllocated());
        TEST_EXPECT_EQ(Map.GetAllocatedSize(), 0);
        TEST_EXPECT_EQ(*Map.Find(2), 20);

        for (int32 Index = 4; Index < 32; ++Index)
        {
            Map.Add(Index, Index * 10);
        }

        TEST_EXPECT_EQ(Map.Size(), 32);
        TEST_EXPECT(Map.IsHeapAllocated());
        TEST_EXPECT(*Map.Find(31) == 310);

        TInlineMap<int32, int32, 4> Copied = Map;
        TEST_EXPECT_EQ(Copied.Size(), 32);
        TEST_EXPECT_EQ(*Copied.Find(0), 0);

        TInlineMap<int32, int32, 4> Moved = Move(Map);
        TEST_EXPECT_EQ(Moved.Size(), 32);
        TEST_EXPECT_EQ(Map.Size(), 0);
        TEST_EXPECT(!Map.IsHeapAllocated());
        TEST_EXPECT_EQ(*Moved.Find(7), 70);

        TInlineMap<FString, int32, 4> Strings;
        Strings.Add(FString(TEXT("alpha")), 1);
        Strings.Add(FString(TEXT("beta")), 2);
        TEST_EXPECT(!Strings.IsHeapAllocated());
        TEST_EXPECT_EQ(*Strings.Find(FString(TEXT("beta"))), 2);

        Moved.Reset();
        TEST_EXPECT(!Moved.IsHeapAllocated());
        TEST_EXPECT(Moved.IsEmpty());
    }

    TEST_END();
}
#endif
