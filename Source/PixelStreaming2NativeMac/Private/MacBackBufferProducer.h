// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs
//
// MacBackBufferProducer — our own IPixelStreaming2VideoProducer that hooks Slate's
// OnBackBufferReadyToPresent and pushes the backbuffer downstream as a sampleable
// RHI texture.
//
// Why not use Epic's FVideoProducerBackBuffer? Its Mac-specific patch tries to
// convert the backbuffer format via a shader pass that requires ShaderResource
// (SRV) access on the backbuffer. UE 5.7 Mac backbuffers don't have SRV access —
// Slate creates them with flags 0x40001 = RenderTargetable + Presentable only.
// This crashes at RHI.cpp:1764 ("Attempted to create SRV from texture which was
// not created with TexCreate_ShaderResource").
//
// Our fix: hardware-blit the backbuffer (true GPU CopyTexture, no shader, no SRV
// needed on src) into our own intermediate texture allocated with
// RenderTargetable + ShaderResource. Downstream PixelCapture/I420 converters can
// then sample our intermediate safely.
//
// Cross-Mac robustness:
//  - Allocates intermediate matching ANY backbuffer format (PF_A2B10G10R10,
//    PF_B8G8R8A8, PF_FloatRGBA HDR, etc.) — CopyTexture works as a hardware blit
//    whenever src+dst format match.
//  - Texture pool of 3 entries avoids per-frame RHICreateTexture allocation
//    pressure; reallocates on resolution/format change.
//  - Diagnostic logging on first frame + every 600 (10s @60fps) — gives us a
//    paper trail when testing on Macs that misbehave.

#pragma once

#include "CoreMinimal.h"
#include "IPixelStreaming2VideoProducer.h"
#include "RHI.h"

namespace UE::PixelStreaming2NativeMac
{
	class FMacBackBufferProducer
		: public IPixelStreaming2VideoProducer
		, public TSharedFromThis<FMacBackBufferProducer>
	{
	public:
		static TSharedPtr<FMacBackBufferProducer> Create();
		virtual ~FMacBackBufferProducer();

		virtual EVideoProducerCapabilities GetCapabilities() override { return EVideoProducerCapabilities::Default; }
		virtual FString ToString() override { return TEXT("MacBackBufferProducer"); }

	private:
		FMacBackBufferProducer() = default;
		void OnBackBufferReady(SWindow& SlateWindow, const FTextureRHIRef& FrameBuffer);

		// Pool of 3 intermediates. With downstream pipelines that consume within
		// ~1 frame this is safe even if older frames are still in flight. Cycles
		// in round-robin; reallocates entries that don't match current format/
		// dimensions (handles window resize).
		struct FPoolSlot
		{
			FTextureRHIRef Texture;
			EPixelFormat   Format = PF_Unknown;
			FIntPoint      Extent = FIntPoint::ZeroValue;
		};
		static constexpr int kPoolSize = 3;
		FPoolSlot      Pool[kPoolSize];
		int            NextSlotIndex = 0;

		FTextureRHIRef AcquireIntermediate(EPixelFormat Format, const FIntPoint& Extent);

		// Diagnostics — render-thread only, no atomic needed.
		uint64       FrameCounter = 0;
		uint64       ErrorCounter = 0;
		EPixelFormat LastLoggedFormat = PF_Unknown;
		FIntPoint    LastLoggedExtent = FIntPoint::ZeroValue;
		uint64       LastLoggedFlags = 0;

		FDelegateHandle DelegateHandle;
	};
} // namespace UE::PixelStreaming2NativeMac
