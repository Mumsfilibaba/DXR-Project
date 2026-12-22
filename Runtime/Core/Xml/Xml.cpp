#include "Core/Xml/Xml.h"
#include "Core/Filesystem/File.h"
#include "Core/Platform/PlatformFile.h"

bool Xml::Parse(const uint8* Data, uint64 Size, FXmlDocument& OutDocument, FXmlError* OutError, EXmlParseFlags Flags)
{
    FXmlReader Reader(Flags);
    return Reader.Parse(Data, Size, OutDocument, OutError);
}

bool Xml::LoadFromFile(const FString& Filename, FXmlDocument& OutDocument, FXmlError* OutError, EXmlParseFlags Flags)
{
    const auto ReportFailure = [OutError](const CHAR_T* Message)
    {
        if (OutError)
        {
            *OutError         = FXmlError();
            OutError->Message = Message;
        }

        return false;
    };

    TFileRef<IPlatformFile> SourceFile = FPlatformFile::OpenForRead(Filename);
    if (!SourceFile.IsValid())
    {
        return ReportFailure(TEXT("the file could not be opened for reading"));
    }

    TArray<uint8> Bytes;
    if (!File::ReadFile(SourceFile.Get(), Bytes))
    {
        return ReportFailure(TEXT("the file could not be read"));
    }

    return Xml::Parse(Bytes.Data(), static_cast<uint64>(Bytes.Size()), OutDocument, OutError, Flags);
}

bool Xml::ToString(const FXmlDocument& Document, FString& OutText, FString* OutError, EXmlWriteFlags Flags)
{
    FString Text;
    if (!FXmlWriter(Flags).Write(Document, Text, OutError))
    {
        return false;
    }

    OutText = ::Move(Text);
    return true;
}

bool Xml::SaveToFile(const FString& Filename, const FXmlDocument& Document, FString* OutError, EXmlWriteFlags Flags)
{
    FString Text;
    if (!Xml::ToString(Document, Text, OutError, Flags))
    {
        return false;
    }

    if (!File::ReplaceTextFile(Filename, Text))
    {
        if (OutError)
        {
            *OutError = TEXT("the file could not be written");
        }

        return false;
    }

    return true;
}
