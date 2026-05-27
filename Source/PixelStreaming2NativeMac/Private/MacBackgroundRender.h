// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs
//
// MacBackgroundRender — module-level helpers that make UE keep producing render
// frames when its window is minimized, hidden, off-screen, or the Mac is
// clamshelled/locked. Critical for hosts that run UE invisibly (off-screen,
// minimized, or behind another window).
//
// What this fixes:
//  - UE's game thread idles with FPlatformProcess::Sleep(0.1) when not foreground
//    (governed by `t.IdleWhenNotForeground`)
//  - Slate throttles UI tick when window unfocused (`Slate.bAllowThrottling`)
//  - GameEngine uses less CPU in background (`bUseLessCPUWhenInBackground`)
//  - macOS App Nap suspends the entire process when no UI activity (defeated via
//    NSProcessInfo activity token)
//
// What this doesn't (yet) fix:
//  - CAMetalLayer's drawable may go nil when the window is fully occluded.
//    Mitigation: launch UE with `-RenderOffScreen` cmdline, which uses an
//    offscreen FBO instead of CAMetalLayer.

#pragma once

#include "CoreMinimal.h"

namespace UE::PixelStreaming2NativeMac
{
	class FMacBackgroundRender
	{
	public:
		// Call once at module startup AFTER PS2 OnReady fires. Sets CVars + grabs
		// an NSProcessInfo activity token. Safe to call multiple times (idempotent
		// for CVars; activity token is created once).
		static void Apply();

		// Call at module shutdown. Releases the NSProcessInfo activity token.
		static void Release();

	private:
		static void* ActivityToken; // really id<NSObject>; void* to keep this .h ObjC-free
		static bool  bCVarsApplied;
	};
} // namespace UE::PixelStreaming2NativeMac
