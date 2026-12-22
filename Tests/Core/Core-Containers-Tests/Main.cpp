#include <Core/CoreTypes.h>
#include <Core/CoreDefines.h>
#include <Core/CoreGlobals.h>
#include <Core/Memory/Malloc.h>
#include <Core/Platform/PlatformMisc.h>

#include "TestCommon/TestHarness.h"
#include "TestCommon/TestMacros.h"
#include "LaunchProgram/ProgramEntry.h"

#include "Array_Test.h"
#include "SharedPtr_Test.h"
#include "Function_Test.h"
#include "StaticArray_Test.h"
#include "ArrayView_Test.h"
#include "Delegate_Test.h"
#include "String_Test.h"
#include "StringConversion_Test.h"
#include "Optional_Test.h"
#include "Queue_Test.h"
#include "Variant_Test.h"
#include "BitArray_Test.h"
#include "Map_Test.h"
#include "Set_Test.h"
#include "MultiMap_Test.h"
#include "UniquePtr_Test.h"
#include "PriorityQueue_Test.h"
#include "LinkedList_Test.h"
#include "StringView_Test.h"
#include "StaticString_Test.h"
#include "StringOrder_Test.h"
#include "CRC_Test.h"
#include "Sort_Test.h"
#include "UniformGrid2D_Test.h"
#include "RingBuffer_Test.h"

/**
 *  Check for memory leaks 
 */
#ifdef PLATFORM_WINDOWS
#define _CRTDBG_MAP_ALLOC
#include <cstdlib>
#include <crtdbg.h>
#endif

#define ENABLE_CUSTOM_MEMORY (1)

#if ENABLE_CUSTOM_MEMORY
#include <Core/Memory/NewOperators.h>
IMPLEMENT_NEW_AND_DELETE_OPERATORS();
#endif

struct FDebuggerOutputDevice : public IOutputDevice
{
    virtual void Log(const FString& Message)
    {
        FPlatformMisc::OutputDebugString(Message.Data());
        FPlatformMisc::OutputDebugString(TEXT("\n"));
    }

    virtual void Log(ELogSeverity Severity, const FString& Message)
    {
        Log(Message);
    }
};

/**
 * Tests
 */

DISABLE_UNREFERENCED_VARIABLE_WARNING

static void Tests()
{
#if RUN_TARRAY_TEST
    RUN_TEST(TEXT("Array"), TArray_Test());
#endif

#if RUN_TSHAREDPTR_TEST
    RUN_TEST(TEXT("SharedPtr"), TSharedPtr_Test());
#endif

#if RUN_TFUNCTION_TEST
    RUN_TEST(TEXT("Function"), TFunction_Test());
#endif

#if RUN_TSTATICARRAY_TEST
    RUN_TEST(TEXT("StaticArray"), TStaticArray_Test());
#endif

#if RUN_TARRAYVIEW_TEST
    RUN_TEST(TEXT("ArrayView"), TArrayView_Test());
#endif

#if RUN_TDELEGATE_TEST
    RUN_TEST(TEXT("Delegate"), TDelegate_Test());
#endif

#if RUN_TSTRING_TEST
    RUN_TEST(TEXT("String"), TString_Test());
#endif

#if RUN_TSTRINGCONVERSION_TEST
    RUN_TEST(TEXT("StringConversion"), TStringConversion_Test());
#endif

#if RUN_TOPIONAL_TEST
    RUN_TEST(TEXT("Optional"), TOptional_Test());
#endif

#if RUN_TQUEUE_TEST
    RUN_TEST(TEXT("Queue"), TQueue_Test());
#endif

#if RUN_TVARIANT_TEST
    RUN_TEST(TEXT("Variant"), TVariant_Test());
#endif

#if RUN_TBITARRAY_TEST
    RUN_TEST(TEXT("BitArray"), TBitArray_Test());
#endif

#if RUN_TSTATICBITARRAY_TEST
    RUN_TEST(TEXT("StaticBitArray"), TStaticBitArray_Test());
#endif

#if RUN_TMAP_TEST
    RUN_TEST(TEXT("Map"), TMap_Test());
#endif

#if RUN_TSET_TEST
    RUN_TEST(TEXT("Set"), TSet_Test());
#endif

#if RUN_TMULTIMAP_TEST
    RUN_TEST(TEXT("MultiMap"), TMultiMap_Test());
#endif

#if RUN_TUNIQUEPTR_TEST
    RUN_TEST(TEXT("UniquePtr"), TUniquePtr_Test());
#endif

#if RUN_TPRIORITYQUEUE_TEST
    RUN_TEST(TEXT("PriorityQueue"), TPriorityQueue_Test());
#endif

#if RUN_TLINKEDLIST_TEST
    RUN_TEST(TEXT("LinkedList"), TLinkedList_Test());
#endif

#if RUN_STRINGVIEW_SUITE
    RUN_TEST(TEXT("StringView"), StringView_Suite());
#endif

#if RUN_STATICSTRING_SUITE
    RUN_TEST(TEXT("StaticString"), StaticString_Suite());
#endif

#if RUN_STRINGORDER_SUITE
    RUN_TEST(TEXT("StringOrder"), StringOrder_Suite());
#endif

#if RUN_CRC_TEST
    RUN_TEST(TEXT("CRC32"), CRC_Test());
#endif

#if RUN_SORT_TEST
    RUN_TEST(TEXT("Sort"), Sort_Test());
#endif

#if RUN_UNIFORMGRID2D_TEST
    RUN_TEST(TEXT("UniformGrid2D"), UniformGrid2D_Test());
#endif

#if RUN_RINGBUFFER_TEST
    RUN_TEST(TEXT("RingBuffer"), RingBuffer_Test());
#endif
}

/**
 * Main
 */
static int32 RunContainerTests()
{
#ifdef _WIN32
    _CrtSetDbgFlag(_CRTDBG_ALLOC_MEM_DF | _CRTDBG_LEAK_CHECK_DF);
#endif

    TestHarness::Initialize(TEXT("TestResults_Core.log"));
    LOG_INFO("=== Container Tests ===");

#if RUN_TESTS
    Tests();
#endif

    const int32 ExitCode = TestHarness::Report();
    TestHarness::Shutdown();

    // NOTE: If this reports no memory-leaks, that is probably false positives
    if (GMalloc)
    {
        FDebuggerOutputDevice OutputDevice;
        GMalloc->DumpAllocations(&OutputDevice);
    }

    FPlatformStackTrace::ReleaseSymbols();
    return ExitCode;
}

ENABLE_UNREFERENCED_VARIABLE_WARNING

IMPLEMENT_PROGRAM_MAIN(TEXT("Core-Containers-Tests"), RunContainerTests);
