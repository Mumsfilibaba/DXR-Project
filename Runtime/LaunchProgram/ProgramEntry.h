#pragma once
#include "LaunchProgram/ProgramLoop.h"
#include "Core/Containers/Array.h"
#include "Core/Containers/String.h"

// Pointers, set before any constructor runs, so a program's registrar can't be undone by theirs coming after it
extern const CHAR_T* GProgramTitle;
extern int32 (*GProgramBody)();

extern TArray<FString> GProgramArgs;

#define IMPLEMENT_PROGRAM_MAIN(Title, BodyFn) \
    struct FProgramMainRegistrar \
    { \
        FProgramMainRegistrar() \
        { \
            GProgramTitle = (Title); \
            GProgramBody  = (BodyFn); \
        } \
    }; \
    static FProgramMainRegistrar GProgramMainRegistrar;
