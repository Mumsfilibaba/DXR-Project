#include "StringOrder_Test.h"

#if RUN_STRINGORDER_SUITE
#include "TestUtils.h"

#include <Core/Containers/Array.h>
#include <Core/Containers/StaticString.h>
#include <Core/Containers/String.h>
#include <Core/Containers/StringView.h>

// The same for every kind of string, each given the same text
template<typename StringType>
static bool TestStringOrder()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("A string that starts another isn't it, and comes before it, however the two are compared"));
    {
        const StringType Short(TEXT("Wall"));
        const StringType Long(TEXT("Wall_N"));
        TEST_EXPECT(Short.Compare(Long) < 0 && Long.Compare(Short) > 0 && Short.Compare(Short) == 0);
        TEST_EXPECT(Short.Compare(TEXT("Wall_N")) < 0 && Long.Compare(TEXT("Wall")) > 0 && Short.Compare(TEXT("Wall")) == 0);
        TEST_EXPECT(Short.Compare(TEXT("Wall_N"), 4) == 0 && Short.Compare(TEXT("Wall_N"), 5) < 0 && Long.Compare(TEXT("Wall_N"), 5) > 0);
        TEST_EXPECT(Short.Compare(TEXT("WALL"), EStringCaseType::NoCase) == 0 && Short.Compare(TEXT("WALL_N"), EStringCaseType::NoCase) < 0 && Long.Compare(TEXT("WALL"), EStringCaseType::NoCase) > 0);
        TEST_EXPECT(!(Short == Long) && !(Short == TEXT("Wall_N")) && !(TEXT("Wall_N") == Short) && !(Long == TEXT("Wall")) && !(TEXT("Wall") == Long));
        TEST_EXPECT(Short != Long && Short != TEXT("Wall_N") && TEXT("Wall") != Long && Short == Short && Short == TEXT("Wall") && TEXT("Wall") == Short);
        TEST_EXPECT(Short < Long && Short <= Long && !(Short > Long) && !(Short >= Long) && Short <= Short && Short >= Short && !(Short < Short) && !(Short > Short));
        TEST_EXPECT(StringType(TEXT("")) < Short && StringType(TEXT("")) == TEXT("") && StringType(TEXT("")).Compare(Short) < 0);
    }

    TEST_SECTION(TEXT("What's before the end decides first, whichever string is longer"));
    {
        TEST_EXPECT(StringType(TEXT("B")) > StringType(TEXT("Abc")) && StringType(TEXT("Abc")) < StringType(TEXT("B")));
        TEST_EXPECT(StringType(TEXT("b")).Compare(TEXT("ABC"), EStringCaseType::NoCase) > 0);
    }

    TEST_SECTION(TEXT("A c-string on the left is compared from its side"));
    {
        const StringType Middle(TEXT("M"));
        TEST_EXPECT(TEXT("A") < Middle && TEXT("A") <= Middle && !(TEXT("A") > Middle) && !(TEXT("A") >= Middle));
        TEST_EXPECT(TEXT("Z") > Middle && TEXT("Z") >= Middle && !(TEXT("Z") < Middle) && !(TEXT("Z") <= Middle));
        TEST_EXPECT(TEXT("M") <= Middle && TEXT("M") >= Middle && !(TEXT("M") < Middle) && !(TEXT("M") > Middle));
    }

    TEST_SECTION(TEXT("Nothing but an empty string is found in an empty one"));
    {
        const StringType Empty(TEXT(""));
        const auto       IsX = [](CHAR_T Char) { return Char == 'x'; };
        TEST_EXPECT(Empty.Find(TEXT("x")) == StringType::InvalidIndex && Empty.FindLast(TEXT("x")) == StringType::InvalidIndex && Empty.Find(TEXT("X"), EStringCaseType::NoCase) == StringType::InvalidIndex);
        TEST_EXPECT(Empty.FindChar('x') == StringType::InvalidIndex && Empty.FindLastChar('x') == StringType::InvalidIndex);
        TEST_EXPECT(Empty.FindCharWithPredicate(IsX) == StringType::InvalidIndex && Empty.FindLastCharWithPredicate(IsX) == StringType::InvalidIndex);
        TEST_EXPECT(!Empty.Contains(TEXT("x")) && !Empty.Contains('x') && Empty.Find(TEXT("")) == 0 && Empty.FindLast(TEXT("")) == 0);
        TEST_EXPECT(Empty.Find(static_cast<const CHAR_T*>(nullptr)) == StringType::InvalidIndex && Empty.FindLast(static_cast<const CHAR_T*>(nullptr)) == StringType::InvalidIndex);

        // One that never held any text
        const StringType None;
        TEST_EXPECT(None.Find(TEXT("x")) == StringType::InvalidIndex && None.FindLast(TEXT("x")) == StringType::InvalidIndex && None.FindChar('x') == StringType::InvalidIndex && None.FindLastChar('x') == StringType::InvalidIndex);
        TEST_EXPECT(None.Find(TEXT("X"), EStringCaseType::NoCase) == StringType::InvalidIndex && None.Find(TEXT("")) == 0 && None == Empty && None < StringType(TEXT("x")));
    }

    TEST_SECTION(TEXT("A zero inside a string is a character like any other"));
    {
        const StringType Model(TEXT("Wood\0Model"), 10);
        const StringType Video(TEXT("Wood\0Video"), 10);
        const StringType Lower(TEXT("wood\0model"), 10);
        TEST_EXPECT(Model.Length() == 10 && Model == StringType(TEXT("Wood\0Model"), 10) && Model != Video && Model < Video && Video > Model && Model != TEXT("Wood") && StringType(TEXT("Wood")) < Model);
        TEST_EXPECT(!Model.Equals(Video, EStringCaseType::NoCase) && Model.Equals(Lower, EStringCaseType::NoCase) && Model.Compare(Lower, EStringCaseType::NoCase) == 0 && Model.Compare(Video, EStringCaseType::NoCase) < 0);
        TEST_EXPECT(Model.Find(TEXT("Model")) == 5 && Model.Find(TEXT("MODEL"), EStringCaseType::NoCase) == 5 && Model.FindLast(TEXT("Wood")) == 0 && Model.FindLast(TEXT("Model")) == 5 && Model.FindChar('M') == 5);
        TEST_EXPECT(Model.StartsWith(TEXT("Wood\0Mo"), 7) && !Model.StartsWith(TEXT("Wood\0Vi"), 7) && Model.EndsWith(TEXT("d\0Model"), 7) && !Model.EndsWith(TEXT("d\0Video"), 7));
        TEST_EXPECT(Model.Contains(StringType(TEXT("d\0M"), 3)) && !Model.Contains(StringType(TEXT("d\0V"), 3)));
    }

    TEST_SECTION(TEXT("Searching on from a match, up to and past the end, and back from one"));
    {
        const StringType Path(TEXT("a/b/"));
        const auto       IsSlash = [](CHAR_T Char) { return Char == '/'; };
        TEST_EXPECT(Path.FindChar('/') == 1 && Path.FindChar('/', 2) == 3 && Path.FindChar('/', 3) == 3 && Path.FindChar('/', 4) == StringType::InvalidIndex && Path.FindChar('/', 9) == StringType::InvalidIndex);
        TEST_EXPECT(Path.Find(TEXT("/")) == 1 && Path.Find(TEXT("/"), 2) == 3 && Path.Find(TEXT("/"), 4) == StringType::InvalidIndex && Path.Find(TEXT("/"), 9) == StringType::InvalidIndex);
        TEST_EXPECT(Path.Find(TEXT("B"), EStringCaseType::NoCase, 2) == 2 && Path.Find(TEXT("B"), EStringCaseType::NoCase, 4) == StringType::InvalidIndex);
        TEST_EXPECT(Path.FindCharWithPredicate(IsSlash, 2) == 3 && Path.FindCharWithPredicate(IsSlash, 4) == StringType::InvalidIndex);

        // Backwards, the position is the end of what's searched
        TEST_EXPECT(Path.FindLastChar('/') == 3 && Path.FindLastChar('/', 4) == 3 && Path.FindLastChar('/', 3) == 1 && Path.FindLastChar('/', 1) == StringType::InvalidIndex && Path.FindLastChar('/', 0) == StringType::InvalidIndex && Path.FindLastChar('/', 9) == 3);
        TEST_EXPECT(Path.FindLast(TEXT("/")) == 3 && Path.FindLast(TEXT("/"), 3) == 1 && Path.FindLast(TEXT("/"), 1) == StringType::InvalidIndex);
        TEST_EXPECT(Path.FindLastCharWithPredicate(IsSlash, 3) == 1 && Path.FindLastCharWithPredicate(IsSlash, 1) == StringType::InvalidIndex && Path.FindLastCharWithPredicate(IsSlash) == 3);
    }

    TEST_END();
}

// What a c-string made of the text sees has to be what the length says
template<typename StringType>
static bool IsText(const StringType& String, const CHAR_T* Text)
{
    return String == Text && String.Data()[String.Length()] == 0 && CString::Strcmp(*String, Text) == 0;
}

// The same for the strings that own their text
template<typename StringType>
static bool TestStringChanges()
{
    TEST_BEGIN();

    TEST_SECTION(TEXT("Trimmed text ends where its length says"));
    {
        const StringType Spaced(TEXT("  Wall \t "));
        StringType Both(Spaced), Start(Spaced), End(Spaced), Blank(TEXT("   ")), Clean(TEXT("Wall")), Empty(TEXT(""));
        Both.TrimInline();
        Start.TrimStartInline();
        End.TrimEndInline();
        Blank.TrimInline();
        Clean.TrimInline();
        Empty.TrimInline();
        TEST_EXPECT(IsText(Both, TEXT("Wall")) && IsText(Start, TEXT("Wall \t ")) && IsText(End, TEXT("  Wall")) && IsText(Blank, TEXT("")) && IsText(Clean, TEXT("Wall")) && IsText(Empty, TEXT("")));

        // One whose text has been moved away
        const StringType Moved(::Move(Clean));
        Clean.TrimInline();
        TEST_EXPECT(IsText(Moved, TEXT("Wall")) && Clean.IsEmpty());
    }

    TEST_SECTION(TEXT("Removing, inserting and replacing, up to the end"));
    {
        StringType Text(TEXT("Wall_N"));
        Text.Remove(4, 2);
        TEST_EXPECT(IsText(Text, TEXT("Wall")));
        Text.Remove(0, 1);
        TEST_EXPECT(IsText(Text, TEXT("all")));
        Text.Insert('B', 0);
        Text.Insert('s', 4);
        TEST_EXPECT(IsText(Text, TEXT("Balls")));
        Text.Insert(TEXT("oon"), 5);
        Text.Insert(TEXT("Red"), 0);
        TEST_EXPECT(IsText(Text, TEXT("RedBallsoon")));
        Text.Replace(TEXT("Box"), 8);
        Text.Replace(TEXT("Tea"), 0);
        TEST_EXPECT(IsText(Text, TEXT("TeaBallsBox")));
    }

    TEST_SECTION(TEXT("Appending its own text, and assigning another kind of string"));
    {
        StringType Text(TEXT("ab"));
        for (int32 Round = 0; Round < 3; ++Round)
        {
            Text.Append(Text);
        }

        TEST_EXPECT(IsText(Text, TEXT("abababababababab")));
        Text.Append(Text.Data() + 13, 2);
        TEST_EXPECT(IsText(Text, TEXT("ababababababababba")));
        Text = FStringView(TEXT("Wall_N"), 4);
        TEST_EXPECT(IsText(Text, TEXT("Wall")));
    }

    TEST_SECTION(TEXT("Text is copied past a zero in it"));
    {
        StringType Text(TEXT("A\0B"), 3);
        TEST_EXPECT(Text.Length() == 3 && Text[2] == 'B');
        Text.Append(TEXT("C\0D"), 3);
        TEST_EXPECT(Text.Length() == 6 && Text[2] == 'B' && Text[3] == 'C' && Text[5] == 'D');
        Text.Insert(TEXT("E\0F"), 3, 0);
        Text.Replace(TEXT("G\0H"), 3, 3);
        TEST_EXPECT(Text.Length() == 9 && Text[0] == 'E' && Text[2] == 'F' && Text[3] == 'G' && Text[5] == 'H' && Text[8] == 'D');

        CHAR_T Buffer[8];
        Text.CopyToBuffer(Buffer, 8, 6);
        TEST_EXPECT(Buffer[0] == 'C' && Buffer[1] == 0 && Buffer[2] == 'D' && Buffer[3] == 0);

        const StringType Copy(Text);
        TEST_EXPECT(Copy == Text && Copy[8] == 'D' && Text.SubString(6, 3) == StringType(TEXT("C\0D"), 3));
    }

    TEST_END();
}

bool StringOrder_Suite()
{
    TEST_BEGIN();

    TEST_EXPECT(TestStringOrder<FString>());
    TEST_EXPECT(TestStringOrder<FStringView>());
    TEST_EXPECT(TestStringOrder<FStaticString<32>>());
    TEST_EXPECT(TestStringChanges<FString>());
    TEST_EXPECT(TestStringChanges<FStaticString<32>>());

    TEST_SECTION(TEXT("Text longer than a static string is shortened to fit it"));
    {
        struct
        {
            FStaticString<8> Text{ TEXT("Wallpaper") };
            uint32           Behind = 0x12345678;
        } Fixed;

        const FStaticString<8> Counted(TEXT("Wallpaper"), 9);
        const FStaticString<8> Copied(FString(TEXT("Wallpaper")));
        TEST_EXPECT(IsText(Fixed.Text, TEXT("Wallpap")) && Fixed.Behind == 0x12345678 && IsText(Counted, TEXT("Wallpap")) && IsText(Copied, TEXT("Wallpap")) && IsText(FStaticString<8>(TEXT("Wallpap")), TEXT("Wallpap")));
    }

    TEST_SECTION(TEXT("A view that ends before its text does is only what's in it"));
    {
        const FStringView Wall(TEXT("Wall_N"), 4);
        TEST_EXPECT(Wall == TEXT("Wall") && TEXT("Wall") == Wall && Wall != TEXT("Wall_N") && Wall.Compare(TEXT("Wall")) == 0 && Wall.Compare(TEXT("Wall_N")) < 0 && Wall < TEXT("Wall_") && Wall.Compare(TEXT("WALL"), EStringCaseType::NoCase) == 0);
        TEST_EXPECT(Wall.FindChar('N') == FStringView::InvalidIndex && Wall.Find(TEXT("_")) == FStringView::InvalidIndex);
        TEST_EXPECT(Wall.StartsWith(TEXT("Wall")) && !Wall.StartsWith(TEXT("Wall_")) && FStringView(TEXT("Wall_N") + 4, 2).EndsWith(TEXT("_N")) && !FStringView(TEXT("Wall_N") + 4, 2).EndsWith(TEXT("Wall_N")));
    }

    TEST_SECTION(TEXT("Only what's in a view is searched for, whatever follows it"));
    {
        const FStringView Slash(TEXT("/b"), 1);
        const FStringView None(TEXT("x"), 0);
        const FString     Path(TEXT("a/c/d"));
        TEST_EXPECT(Path.Find(Slash) == 1 && Path.Find(Slash, 2) == 3 && Path.Find(Slash, EStringCaseType::NoCase) == 1 && Path.FindLast(Slash) == 3 && Path.FindLast(Slash, 3) == 1 && Path.FindLast(Slash, EStringCaseType::NoCase) == 3);
        TEST_EXPECT(Path.Contains(Slash) && Path.Contains(Slash, EStringCaseType::NoCase) && !Path.Contains(FStringView(TEXT("/b"))) && Path.Find(None) == 0 && Path.Contains(FString()));
        TEST_EXPECT(FStringView(Path).Find(Slash) == 1 && FStringView(Path).FindLast(Slash) == 3 && FStringView(Path).Contains(Slash) && FStaticString<8>(TEXT("a/c/d")).Find(Slash) == 1 && FStaticString<8>(TEXT("a/c/d")).FindLast(Slash) == 3 && FStaticString<8>(TEXT("a/c/d")).Contains(Slash));
    }

    TEST_SECTION(TEXT("A long string's own text moves with it as it grows"));
    {
        // Long enough for memory of its own, which can't be read any more once the string has moved
        FString Text;
        Text.Resize(4 * 1024 * 1024);
        for (int32 Index = 0; Index < Text.Length(); ++Index)
        {
            Text[Index] = static_cast<CHAR_T>('a' + Index % 23);
        }

        const int32 Length = Text.Length();
        Text.Append(Text);

        bool bSame = Text.Length() == Length * 2;
        for (int32 Index = 0; bSame && Index < Length; ++Index)
        {
            bSame = Text[Length + Index] == Text[Index];
        }

        TEST_EXPECT(bSame);
    }

    TEST_SECTION(TEXT("Sorting puts each string before the ones it starts"));
    {
        TArray<FString> Names = { TEXT("Wall_N"), TEXT("Wall"), TEXT("Wall_A"), TEXT("") };
        Names.Sort();
        TEST_EXPECT(Names[0].IsEmpty() && Names[1] == TEXT("Wall") && Names[2] == TEXT("Wall_A") && Names[3] == TEXT("Wall_N"));
    }

    TEST_END();
}

#endif
