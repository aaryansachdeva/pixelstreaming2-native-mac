// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#pragma once

#include "IPixelStreaming2Streamer.h"

namespace UE::PixelStreaming2NativeMac
{
	// Mirrors FRTCStreamerFactory but produces FNativeMacStreamer instances.
	// Registers itself with IPixelStreaming2StreamerFactory via the parent ctor.
	// PS2's CreateStreamer(id, "NativeMac") will dispatch here.
	class FNativeMacStreamerFactory : public IPixelStreaming2StreamerFactory
	{
	public:
		FNativeMacStreamerFactory();
		virtual ~FNativeMacStreamerFactory() = default;

		virtual FString GetStreamType() override;

	private:
		// Only FPixelStreaming2Module calls this; befriended through the interface.
		virtual TSharedPtr<IPixelStreaming2Streamer> CreateNewStreamer(const FString& StreamerId) override;
	};

	static const FString NATIVE_MAC_STREAM_TYPE = TEXT("NativeMac");
} // namespace UE::PixelStreaming2NativeMac
