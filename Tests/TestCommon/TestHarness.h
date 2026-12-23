#pragma once
#include <Core/CoreTypes.h>

#include "TestConsoleOutputDevice.h"

struct TestHarness
{
public:
    static void Initialize(const CHAR_T* LogFileName = TEXT("TestResults.log"));
    static void Shutdown();

    static void AddPass();
    static void AddFail();
    static void AddResult(bool bPassed);

    static int32 GetNumPassed();
    static int32 GetNumFailed();

    /** @return Returns whether a test runs: every one, or only those TESTS_FILTER names, separated by commas */
    static bool IsSelected(const CHAR_T* Name);

    /** @return Returns the exit code: 0 when every test run passed and there was one for each that TESTS_FILTER names */
    static int32 Report();

private:
    static FTestConsoleOutputDevice ConsoleDevice;
    static int32 NumPassed;
    static int32 NumFailed;
};
