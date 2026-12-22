#pragma once
#include "Core/Xml/XmlTypes.h"
#include "Core/Containers/Array.h"
#include "Core/Containers/StringView.h"

enum class EXmlEncoding : uint8
{
    UTF8,
    UTF16LittleEndian,
    UTF16BigEndian,
    Latin1,
    Windows1252
};

// A document's bytes as the text the reader reads: UTF-8 without a byte order mark, whatever they're encoded in, with every line ending
// in one newline. Every byte is checked on the way, so the reader only sees characters XML allows
class FXmlSource
{
public:

    FXmlSource();
    ~FXmlSource();

    /**
     * @brief Find what the document is encoded in and decode it
     * @param bInIsLenient Keep what isn't a character or isn't one XML allows, rather than refuse it
     * @return Returns false for an encoding that isn't read, a byte that isn't in it, or a document over 2 GB. The data has to outlive this
     */
    bool Decode(const uint8* InData, uint64 InSize, bool bInIsLenient, FXmlError& OutError);

    /** @brief Fill in an error's line, column and offset for a position in the text */
    void Locate(int32 TextOffset, FXmlError& OutError) const;

    /** @return Returns true if this is a name for what the document is encoded in */
    NODISCARD bool IsEncodingName(FAnsiStringView Name) const;

    NODISCARD const CHAR_T* GetEncodingName() const;

    NODISCARD FORCEINLINE const TArray<ANSICHAR>& GetText() const
    {
        return Text;
    }

private:
    bool FindEncoding(FXmlError& OutError);

    // Reads one character as the text has it, with \r\n and \r as \n. Returns false for bytes that aren't one, which are skipped singly
    bool ReadCharacter(int32 Position, uint32& OutCodePoint, int32& OutNumBytes) const;
    bool DecodeCharacter(int32 Position, uint32& OutCodePoint, int32& OutNumBytes) const;

    void AppendCharacter(int32 Position, uint32 CodePoint, bool bIsCharacter);

    const uint8*     Data;
    int32            Size;
    int32            First; // Past the byte order mark
    EXmlEncoding     Encoding;
    bool             bIsLenient;
    TArray<ANSICHAR> Text;
};
