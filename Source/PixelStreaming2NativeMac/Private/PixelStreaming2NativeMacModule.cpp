// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#include "PixelStreaming2NativeMacModule.h"

#include "HAL/IConsoleManager.h"
#include "IPixelStreaming2Module.h"
#include "MacBackgroundRender.h"
#include "MacWebRTCFactory.h"
#include "Modules/ModuleManager.h"
#include "NativeMacStreamerFactory.h"
#include "NativeMacLogging.h"

DEFINE_LOG_CATEGORY(LogPixelStreaming2NativeMac);

namespace UE::PixelStreaming2NativeMac
{
	FPixelStreaming2NativeMacModule* FPixelStreaming2NativeMacModule::Singleton = nullptr;

	FPixelStreaming2NativeMacModule* FPixelStreaming2NativeMacModule::GetModule()
	{
		if (!Singleton)
		{
			Singleton = FModuleManager::Get().LoadModulePtr<FPixelStreaming2NativeMacModule>("PixelStreaming2NativeMac");
		}
		return Singleton;
	}

	void FPixelStreaming2NativeMacModule::StartupModule()
	{
#if UE_SERVER
		return;
#else
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("PixelStreaming2NativeMac StartupModule"));

		// Force PS2's DefaultStreamerType CVar to "NativeMac" BEFORE PS2's OnReady
		// fires InitDefaultStreamer. DefaultEngine.ini's [ConsoleVariables] section
		// doesn't reliably apply in packaged builds — packaged builds may pick
		// DefaultRtc instead and crash on the original SRV bug. Setting via code
		// is the only reliable path. Use ECVF_SetByProjectSetting so a user can
		// still override via cmdline if needed.
		if (IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(TEXT("PixelStreaming2.DefaultStreamerType")))
		{
			const FString Current = CVar->GetString();
			if (Current != TEXT("NativeMac"))
			{
				CVar->Set(TEXT("NativeMac"), ECVF_SetByProjectSetting);
				UE_LOG(LogPixelStreaming2NativeMac, Log,
					TEXT("Forced PixelStreaming2.DefaultStreamerType '%s' -> 'NativeMac'"), *Current);
			}
		}
		else
		{
			UE_LOG(LogPixelStreaming2NativeMac, Warning,
				TEXT("PixelStreaming2.DefaultStreamerType CVar not found — will rely on DefaultEngine.ini"));
		}

		// Wait until the PS2 core module is ready before registering our factory.
		// Mirrors what PS2RTC does — gives NVCodec/AVCodecs etc. time to initialize first.
		IPixelStreaming2Module::Get().OnReady().AddLambda([this](IPixelStreaming2Module& CoreModule)
		{
			StreamerFactory = MakeUnique<FNativeMacStreamerFactory>();
			UE_LOG(LogPixelStreaming2NativeMac, Log,
				TEXT("Registered NativeMac streamer factory. Set DefaultStreamerType=NativeMac in DefaultEngine.ini to activate."));

			// Make UE keep rendering frames when window is hidden / minimized /
			// off-screen, and defeat macOS App Nap. Critical for hosts that run
			// UE invisibly (off-screen, minimized, or behind another window).
			FMacBackgroundRender::Apply();

			bStartupCompleted = true;
		});
#endif
	}

	void FPixelStreaming2NativeMacModule::ShutdownModule()
	{
		if (!bStartupCompleted)
		{
			return;
		}
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("PixelStreaming2NativeMac ShutdownModule"));
		StreamerFactory.Reset();
		// libwebrtc threads must be stopped after all peers are gone (streamer dtors did that).
		FMacWebRTCFactory::Shutdown();
		FMacBackgroundRender::Release();
		bStartupCompleted = false;
	}
} // namespace UE::PixelStreaming2NativeMac

IMPLEMENT_MODULE(UE::PixelStreaming2NativeMac::FPixelStreaming2NativeMacModule, PixelStreaming2NativeMac)
