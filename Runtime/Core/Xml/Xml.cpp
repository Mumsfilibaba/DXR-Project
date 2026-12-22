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
