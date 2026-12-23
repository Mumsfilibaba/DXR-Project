#include "AssetCore/AssetFactory.h"
#include "AssetCore/AssetFile.h"
#include "Core/Filesystem/File.h"
#include "Core/Json/Json.h"
#include "Core/Platform/PlatformFile.h"

FAssetImportContext::FAssetImportContext(const FString& InSourcePath, const FString& InDestinationFolder, const FString& InDestinationDirectory, const FJsonValue& InSettings, const FString& InImportName)
    : SourcePath(InSourcePath)
    , DestinationFolder(InDestinationFolder)
    , DestinationDirectory(InDestinationDirectory)
    , Settings(InSettings)
    , ImportName(InImportName)
    , Guids()
    , RequestedGuids()
    , Warnings()
    , CompanionFiles()
    , UsedSettings()
    , AssetStager()
    , BuiltAssetFinder()
{
}

FAssetImportContext::~FAssetImportContext() = default;

void FAssetImportContext::SetSourceBytes(TArray64<uint8>&& InSourceBytes)
{
    SourceBytes = ::Move(InSourceBytes);
}

void FAssetImportContext::SetUsedSettings(const FJsonValue& InUsedSettings)
{
    UsedSettings = InUsedSettings;
}

void FAssetImportContext::FinishAsset(FImportedAsset& Asset)
{
    if (AssetStager && UsedSettings.IsObject())
    {
        AssetStager(Asset, UsedSettings);
    }
}

void FAssetImportContext::SetAssetStager(TFunction<void(FImportedAsset&, const FJsonValue&)>&& InAssetStager)
{
    AssetStager = ::Move(InAssetStager);
}

bool FAssetImportContext::FindBuiltAsset(EAssetType Type, const FString& File, const FJsonValue& BuildSettings, FAssetRef& OutAsset, FJsonValue& OutMeasured)
{
    return BuiltAssetFinder && BuiltAssetFinder(Type, File, BuildSettings, OutAsset, OutMeasured);
}

void FAssetImportContext::SetBuiltAssetFinder(TFunction<bool(EAssetType, const FString&, const FJsonValue&, FAssetRef&, FJsonValue&)>&& InBuiltAssetFinder)
{
    BuiltAssetFinder = ::Move(InBuiltAssetFinder);
}

FGuid FAssetImportContext::GetGuid(const FString& Name, EAssetType Type)
{
    const CHAR_T* TextExtension = AssetTypes::GetTextExtension(Type);
    const FString FileName      = Name + (TextExtension ? TextExtension : FAssetFile::FileExtension);

    if (const FGuid* Known = Guids.Find(FileName))
    {
        return *Known;
    }

    if (const FGuid* Requested = RequestedGuids.Find(Name))
    {
        Guids.Add(FileName, *Requested);
        return *Requested;
    }

    FGuid Guid;

    const FString AssetFile = File::CombinePath(DestinationDirectory, FileName);
    if (FPlatformFile::IsFile(*AssetFile))
    {
        if (TextExtension)
        {
            FJsonValue        Document;
            FString           GuidText;
            const FJsonValue* GuidValue = Json::LoadFromFile(AssetFile, Document) && Document.IsObject() ? Document.Find(TEXT("Guid")) : nullptr;

            if (!GuidValue || !GuidValue->TryGetString(GuidText) || !FGuid::Parse(GuidText, Guid))
            {
                Guid = FGuid();
            }
        }
        else
        {
            FAssetFileReader Reader;
            FString          Error;

            if (Reader.Open(AssetFile, Error))
            {
                Guid = Reader.GetGuid();
            }
        }
    }

    if (!Guid.IsValid())
    {
        Guid = FGuid::Create();
    }

    Guids.Add(FileName, Guid);
    return Guid;
}

void FAssetImportContext::RequestGuid(const FString& Name, const FGuid& Guid)
{
    RequestedGuids.Add(Name, Guid);
}

FString FAssetImportContext::GetAssetPath(const FString& Name, EAssetType Type) const
{
    const CHAR_T* TextExtension = AssetTypes::GetTextExtension(Type);
    return File::CombinePath(DestinationFolder, Name + (TextExtension ? TextExtension : FAssetFile::FileExtension));
}

void FAssetImportContext::AddWarning(const FString& Warning)
{
    Warnings.Add(Warning);
}

void FAssetImportContext::AddCompanionFile(const FString& DiskPath)
{
    const FString Normalized = File::NormalizePath(File::MakeAbsolute(DiskPath));
    const bool    bKnown     = Normalized.Equals(File::NormalizePath(File::MakeAbsolute(SourcePath)), EStringCaseType::NoCase) ||
                               CompanionFiles.ContainsWithPredicate([&Normalized](const FString& Known) { return Known.Equals(Normalized, EStringCaseType::NoCase); });
    if (!bKnown)
    {
        CompanionFiles.Add(Normalized);
    }
}

bool ImportSettings::ReadBool(const FJsonValue& Settings, const CHAR_T* Name, bool& OutValue, FString& OutError)
{
    const FJsonValue* Value = Settings.IsObject() ? Settings.Find(Name) : nullptr;
    if (Value && !Value->TryGetBool(OutValue))
    {
        OutError = FString::Printf(TEXT("%s isn't true or false"), Name);
        return false;
    }

    return true;
}
