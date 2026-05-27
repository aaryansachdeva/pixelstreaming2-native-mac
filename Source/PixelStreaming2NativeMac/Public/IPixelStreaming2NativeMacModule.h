// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleInterface.h"

// Public header for the PixelStreaming2NativeMac module.
//
// This module registers a sibling IPixelStreaming2StreamerFactory with
// PS2 (Type = "NativeMac"). To activate it, set in DefaultEngine.ini:
//
//   [/Script/PixelStreaming2Settings.PixelStreaming2PluginSettings]
//   DefaultStreamerType=NativeMac
//
// Or pass on the cmdline: -PixelStreamingType=NativeMac
//
// Nothing in the rest of the engine needs to include this header. It exists
// to keep the module's public surface explicit and to satisfy UBT's
// expectation of a Public/ folder.

class IPixelStreaming2NativeMacModule : public IModuleInterface
{
public:
	static inline IPixelStreaming2NativeMacModule& Get()
	{
		return FModuleManager::LoadModuleChecked<IPixelStreaming2NativeMacModule>("PixelStreaming2NativeMac");
	}
};
