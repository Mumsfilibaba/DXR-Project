#include "LaunchProgram/ProgramLoop.h"
#include "LaunchProgram/ProgramEntry.h"
#include "Core/Containers/UniquePtr.h"
#include "Core/Misc/ConsoleManager.h"
#include "Core/Misc/OutputDeviceManager.h"
#include "Core/Modules/ModuleImplementation.h"
#include "CoreApplication/Platform/PlatformConsoleWindow.h"

IMPLEMENT_ENGINE_MODULE(IModule, LaunchProgram);

const CHAR_T* GProgramTitle      = TEXT("Program");
int32         (*GProgramBody)()  = nullptr;

TArray<FString> GProgramArgs;

bool FProgramLoop::bExitRequested = false;

void FProgramLoop::RequestExit(const CHAR_T* ExitReason)
{
    if (bExitRequested)
    {
        return;
    }

    bExitRequested = true;
    if (ExitReason && (*ExitReason != '\0'))
    {
        LOG_INFO("[Program] Exit requested: %s", ExitReason);
    }
}

bool FProgramLoop::IsExitRequested()
{
    return bExitRequested;
}

int32 FProgramLoop::Run(const CHAR_T* ConsoleTitle, const TFunction<int32()>& Body)
{
    bExitRequested = false;

    TUniquePtr<IPlatformConsoleWindow> Console(FPlatformConsoleWindow::Create());
    if (!Console)
    {
        LOG_ERROR("[Program] Failed to create the console window");
        return 1;
    }

    const CHAR_T* Title = (ConsoleTitle && (*ConsoleTitle != '\0')) ? ConsoleTitle : TEXT("Program");
    Console->SetTitle(Title);
    Console->Show(true);
    Console->SetOnClosed([]()
    {
        FProgramLoop::RequestExit(nullptr);
    });
    
    FOutputDeviceManager::Get()->RegisterOutputDevice(Console.Get());
    FOutputDeviceManager::Get()->FlushPendingLines();

    FConsoleManager::Get().LoadFromCommandLine();

    int32 Result = 1;
    if (Body)
    {
        TFunction<int32()> BodyCopy = Body;
        Result = BodyCopy();
    }
    else
    {
        LOG_ERROR("[Program] The program has nothing to run");
    }

    FOutputDeviceManager::Get()->UnregisterOutputDevice(Console.Get());
    Console->Show(false);
    return Result;
}
