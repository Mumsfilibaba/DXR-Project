#include "TestHarness.h"
#include "TestConsoleOutputDevice.h"

#include <Core/CoreGlobals.h>
#include <Core/Containers/Array.h>
#include <Core/Containers/String.h>
#include <Core/Misc/OutputDeviceManager.h>
#include <Core/Platform/PlatformMisc.h>

FTestConsoleOutputDevice TestHarness::ConsoleDevice;
int32 TestHarness::NumPassed = 0;
int32 TestHarness::NumFailed = 0;

// The tests TESTS_FILTER names, read when the harness starts
static TArray<FString> SelectedTests;

void TestHarness::Initialize(const CHAR_T* LogFileName)
{
    // No one is watching a test run, so a failed assert has to fail the run rather than block on a dialog
    GIsUnattended = true;

    ConsoleDevice.OpenLogFile(LogFileName);
    FOutputDeviceManager::Get()->RegisterOutputDevice(&ConsoleDevice);
    FOutputDeviceManager::Get()->FlushPendingLines();
    
    NumPassed = 0;
    NumFailed = 0;

    FString Filter;
    SelectedTests.Clear();
    FPlatformMisc::GetEnvironmentVariable(TEXT("TESTS_FILTER"), Filter);
    for (int32 Start = 0; Start < Filter.Length();)
    {
        const int32 Comma = Filter.FindChar(',', Start);
        const int32 End   = Comma >= 0 ? Comma : Filter.Length();
        if (End > Start)
        {
            SelectedTests.Add(Filter.SubString(Start, End - Start));
        }

        Start = End + 1;
    }
}

void TestHarness::Shutdown()
{
    FOutputDeviceManager::Get()->UnregisterOutputDevice(&ConsoleDevice);
    ConsoleDevice.CloseLogFile();
}

void TestHarness::AddPass()
{
    ++NumPassed;
}

void TestHarness::AddFail()
{
    ++NumFailed;
}

void TestHarness::AddResult(bool bPassed)
{
    if (bPassed)
    {
        ++NumPassed;
    }
    else
    {
        ++NumFailed;
    }
}

int32 TestHarness::GetNumPassed()
{
    return NumPassed;
}

int32 TestHarness::GetNumFailed()
{
    return NumFailed;
}

bool TestHarness::IsSelected(const CHAR_T* Name)
{
    return SelectedTests.IsEmpty() || SelectedTests.ContainsWithPredicate([Name](const FString& Selected) { return Selected.Equals(Name, EStringCaseType::NoCase); });
}

int32 TestHarness::Report()
{
    const int32 Total = NumPassed + NumFailed;
    if (NumFailed == 0)
    {
        LOG_INFO("[SUMMARY] All %d test(s) passed", Total);
        return 0;
    }

    LOG_ERROR("[SUMMARY] %d of %d test(s) FAILED", NumFailed, Total);
    return 1;
}
