// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleInterface.h"
#include "Templates/UniquePtr.h"

namespace UE::PixelStreaming2NativeMac
{
	class FNativeMacStreamerFactory;

	class FPixelStreaming2NativeMacModule : public IModuleInterface
	{
	public:
		static FPixelStreaming2NativeMacModule* GetModule();

		// IModuleInterface
		virtual void StartupModule() override;
		virtual void ShutdownModule() override;
		// End IModuleInterface

	private:
		static FPixelStreaming2NativeMacModule* Singleton;

		TUniquePtr<FNativeMacStreamerFactory> StreamerFactory;
		bool bStartupCompleted = false;
	};
} // namespace UE::PixelStreaming2NativeMac
