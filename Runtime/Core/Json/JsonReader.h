#pragma once
#include "Core/Json/JsonValue.h"

// Recursive-descent parser producing a FJsonValue. Reads a StringView, so it never assumes a null 
// terminator and never copies the input. Failures report a line and column rather than just a 
// message, which is what makes a hand-edited scene file or a botched merge resolution recoverable.
class CORE_API FJsonReader
{
public:
    explicit FJsonReader(EJsonParseFlags InFlags = EJsonParseFlags::None, int32 InMaxDepth = JSON_DEFAULT_MAX_DEPTH);
    ~FJsonReader() = default;

    // Succeeds only when the whole input was one valid value. A leading UTF-8 BOM is 
    // skipped, both LF and CRLF are accepted, and OutValue is left untouched on failure.
    bool Parse(const FStringView& Text, FJsonValue& OutValue, FJsonError* OutError = nullptr);

private:
    static void AppendCodePoint(uint32 CodePoint, FString& OutString);

    bool ParseValue(FJsonValue& OutValue, int32 Depth);
    bool ParseObject(FJsonValue& OutValue, int32 Depth);
    bool ParseArray(FJsonValue& OutValue, int32 Depth);
    bool ParseString(FString& OutString);
    bool ParseNumber(FJsonValue& OutValue);
    bool ParseKeyword(const CHAR_T* Keyword, FJsonValue&& Result, FJsonValue& OutValue);

    // Reads the four hex digits of a \uXXXX escape
    bool ParseHexQuad(uint32& OutCodePoint);

    // Appends a code point to OutString in the encoding strings have, combining surrogate pairs
    bool ParseEscape(FString& OutString);

    void SkipWhitespaceAndComments();
    bool SkipComment();

    NODISCARD bool IsAtEnd() const;
    NODISCARD CHAR_T Peek() const;
    NODISCARD CHAR_T PeekAt(int32 Lookahead) const;

    // Consumes one character, keeping the line and column counters in step
    CHAR_T Advance();

    // Consumes Expected and reports an error naming it when the next character differs
    bool Expect(CHAR_T Expected);
    bool Fail(const CHAR_T* Format, ...);

    const CHAR_T* Start;
    const CHAR_T* Current;
    const CHAR_T* End;

    int32 Line;
    int32 LineStartOffset;

    EJsonParseFlags Flags;
    int32           MaxDepth;

    FJsonError Error;
    bool       bHasError;
};
