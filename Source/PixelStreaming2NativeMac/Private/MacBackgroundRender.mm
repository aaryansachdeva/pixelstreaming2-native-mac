// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#include "MacBackgroundRender.h"

#include "HAL/IConsoleManager.h"
#include "NativeMacLogging.h"

#import <Foundation/Foundation.h>

namespace UE::PixelStreaming2NativeMac
{
	void* FMacBackgroundRender::ActivityToken = nullptr;
	bool  FMacBackgroundRender::bCVarsApplied = false;

	static void SetIntCVar(const TCHAR* Name, int32 Value)
	{
		if (IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(Name))
		{
			const int32 Current = CVar->GetInt();
			if (Current != Value)
			{
				CVar->Set(Value, ECVF_SetByCode);
				UE_LOG(LogPixelStreaming2NativeMac, Log,
					TEXT("[BackgroundRender] %s: %d -> %d"), Name, Current, Value);
			}
		}
		else
		{
			UE_LOG(LogPixelStreaming2NativeMac, Verbose,
				TEXT("[BackgroundRender] CVar %s not found (probably fine)"), Name);
		}
	}

	void FMacBackgroundRender::Apply()
	{
		if (!bCVarsApplied)
		{
			// Kill the 100ms game-thread sleep when the editor/game window loses
			// focus. With this off, the render thread keeps producing frames at
			// full rate regardless of focus state.
			SetIntCVar(TEXT("t.IdleWhenNotForeground"), 0);

			// Disable Slate's throttle (which gates FSlateThrottleManager). Without
			// this Slate slows its tick to ~5fps when window is unfocused.
			SetIntCVar(TEXT("Slate.bAllowThrottling"), 0);

			// Avoid occlusion-query stalls when no display is composing the window.
			SetIntCVar(TEXT("r.AllowOcclusionQueries"), 0);

			bCVarsApplied = true;
		}

		// Defeat macOS App Nap. Without this, when the parent app loses focus
		// AppKit can suspend the entire UE process. Activity tokens are the
		// blessed API to opt out.
		if (ActivityToken == nullptr)
		{
			NSActivityOptions Options = (NSActivityOptions)(
				NSActivityUserInitiated |
				NSActivityIdleSystemSleepDisabled |
				NSActivityBackground);
			id Token = [[NSProcessInfo processInfo] beginActivityWithOptions:Options
				reason:@"Pixel Streaming (NativeMac) — keep rendering when in background"];
			// ARC is off in this module — retain manually so the token survives.
			[Token retain];
			ActivityToken = (void*)Token;
			UE_LOG(LogPixelStreaming2NativeMac, Log,
				TEXT("[BackgroundRender] NSProcessInfo activity token acquired (defeats App Nap)"));
		}
	}

	void FMacBackgroundRender::Release()
	{
		if (ActivityToken != nullptr)
		{
			id Token = (id)ActivityToken;
			[[NSProcessInfo processInfo] endActivity:Token];
			[Token release];
			ActivityToken = nullptr;
			UE_LOG(LogPixelStreaming2NativeMac, Log,
				TEXT("[BackgroundRender] NSProcessInfo activity token released"));
		}
	}
} // namespace UE::PixelStreaming2NativeMac
