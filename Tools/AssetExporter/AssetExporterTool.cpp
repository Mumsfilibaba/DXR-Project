#include "AssetExporterTool.h"
#include <AssetCore/AssetExporter.h>
#include <AssetCore/AssetRegistry.h>
#include <AssetCore/ContentMounts.h>
#include <AssetCore/MeshAssetExporter.h>
#include <AssetCore/TextureAssetExporter.h>
#include <Core/Json/Json.h>
#include <Core/Misc/OutputDeviceManager.h>
#include <LaunchProgram/ProgramEntry.h>

// A setting given as Name=Value, the value a number, true or false as JSON has them, and anything else text
static bool AddSetting(const FString& Setting, FJsonValue& Settings)
{
    const int32 Separator = Setting.FindChar('=');
    if (Separator <= 0 || Separator + 1 >= Setting.Length())
    {
        return false;
    }

    const FString Name = Setting.SubString(0, Separator);
    const FString Text = Setting.SubString(Separator + 1, Setting.Length() - Separator - 1);
    FJsonValue    Value;
    if (!Json::Parse(FStringView(Text), Value))
    {
        Value = FJsonValue(Text);
    }

    Settings.RemoveMember(*Name);
    Settings.AddMember(*Name, ::Move(Value));
    return true;
}

bool AssetExporterTool::ParseOptions(FAssetExporterToolOptions& OutOptions, FString& OutError)
{
    for (const FString& Argument : GProgramArgs)
    {
        const int32   Separator = Argument.FindChar('=');
        const FString Name      = Separator < 0 ? Argument : Argument.SubString(0, Separator);
        const FString Value     = Separator < 0 ? FString() : Argument.SubString(Separator + 1, Argument.Length() - Separator - 1);
        if (Name.Equals(TEXT("-help"), EStringCaseType::NoCase) || Name.Equals(TEXT("-?")))
        {
            OutOptions.bShowHelp = true;
        }
        else if (Name.Equals(TEXT("-Replace"), EStringCaseType::NoCase) && Separator < 0)
        {
            OutOptions.bReplace = true;
        }
        else if (Name.Equals(TEXT("-Asset"), EStringCaseType::NoCase) && !Value.IsEmpty())
        {
            OutOptions.Asset = Value;
        }
        else if (Name.Equals(TEXT("-File"), EStringCaseType::NoCase) && !Value.IsEmpty())
        {
            OutOptions.File = Value;
        }
        else if (Name.Equals(TEXT("-Set"), EStringCaseType::NoCase))
        {
            if (!AddSetting(Value, OutOptions.Settings))
            {
                OutError = FString::Printf(TEXT("'%s' isn't a setting's name and value, as in -Set=Mip=2"), *Argument);
                return false;
            }
        }
        else if (!Name.Equals(TEXT("-project"), EStringCaseType::NoCase) && !Name.Equals(TEXT("-engine"), EStringCaseType::NoCase))
        {
            OutError = FString::Printf(TEXT("Unknown option '%s'"), *Argument);
            return false;
        }
    }

    if (!OutOptions.bShowHelp && (OutOptions.Asset.IsEmpty() || OutOptions.File.IsEmpty()))
    {
        OutError = FString(TEXT("Pass -Asset=<virtual path> and -File=<file> to name what to export and where to"));
        return false;
    }

    return true;
}

void AssetExporterTool::PrintUsage()
{
    LOG_INFO("Usage: AssetExporter [-project=<.dxrproject file or its folder>] -Asset=<virtual path> -File=<file> [-Set=<name>=<value>]... [-Replace]");
    LOG_INFO("  Exports an asset, such as /Project/Textures/Brick.dxrasset, to the format the file's extension names:");
    LOG_INFO("  a texture      .dds, every mip as it is stored, or .png, one mip decoded (-Set=Mip=<number>, 0 for the largest)");
    LOG_INFO("  an environment .dds, one cube map (-Set=Cube=<Sky|Specular|Diffuse>), or .png, one face of one of its mips");
    LOG_INFO("                 (-Set=Face=<PositiveX|NegativeX|PositiveY|NegativeY|PositiveZ|NegativeZ> and -Set=Mip=<number> too)");
    LOG_INFO("  a mesh         .obj, with an .mtl and a folder of PNGs beside it for its materials");
    LOG_INFO("  -Replace       Replace files that exist already");
}

EAssetExporterExitCode AssetExporterTool::Run(const FAssetExporterToolOptions& Options)
{
    FAssetRegistry Registry;
    Registry.SetMounts(FContentMounts::CreateDefault());
    Registry.Rescan();

    FAssetExporter Exporter(Registry);
    Exporter.RegisterExporter(MakeSharedPtr<FTextureAssetExporter>());
    Exporter.RegisterExporter(MakeSharedPtr<FMeshAssetExporter>());

    FAssetExportOptions ExportOptions;
    ExportOptions.Settings         = Options.Settings;
    ExportOptions.bReplaceExisting = Options.bReplace;

    const FAssetExportResult Result = Exporter.Export(Options.Asset, Options.File, ExportOptions);
    for (const FString& Warning : Result.Warnings)
    {
        LOG_WARNING("[AssetExporter] %s", *Warning);
    }

    if (Result.Error != EAssetExportError::None)
    {
        LOG_ERROR("[AssetExporter] %s", *Result.Message);
        return Result.Error == EAssetExportError::AssetMissing || Result.Error == EAssetExportError::NoExporter ? EAssetExporterExitCode::InvalidUsage : EAssetExporterExitCode::Failed;
    }

    for (const FString& File : Result.WrittenFiles)
    {
        LOG_INFO("[AssetExporter] Wrote '%s'", *File);
    }

    return EAssetExporterExitCode::Success;
}
