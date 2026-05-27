// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#include "MacBackBufferProducer.h"

#include "Async/Async.h"
#include "Framework/Application/SlateApplication.h"
#include "NativeMacLogging.h"
#include "PixelCaptureInputFrameRHI.h"
#include "PixelFormat.h"
#include "RHI.h"
#include "RHICommandList.h"
#include "RenderingThread.h"

namespace UE::PixelStreaming2NativeMac
{
	// Used in diagnostic logs to make the backbuffer format human-readable.
	static const TCHAR* FormatName(EPixelFormat Format)
	{
		switch (Format)
		{
			case PF_B8G8R8A8:      return TEXT("PF_B8G8R8A8");
			case PF_R8G8B8A8:      return TEXT("PF_R8G8B8A8");
			case PF_A2B10G10R10:   return TEXT("PF_A2B10G10R10");
			case PF_FloatRGBA:     return TEXT("PF_FloatRGBA");
			case PF_FloatR11G11B10: return TEXT("PF_FloatR11G11B10");
			case PF_R16G16B16A16_UNORM: return TEXT("PF_R16G16B16A16_UNORM");
			case PF_R16G16B16A16_SNORM: return TEXT("PF_R16G16B16A16_SNORM");
			default:               return TEXT("PF_OTHER");
		}
	}

	TSharedPtr<FMacBackBufferProducer> FMacBackBufferProducer::Create()
	{
		if (!FSlateApplication::IsInitialized())
		{
			UE_LOG(LogPixelStreaming2NativeMac, Warning, TEXT("[BackBufferProducer] Slate not initialized — producer cannot register"));
			return nullptr;
		}

		TSharedPtr<FMacBackBufferProducer> Producer = TSharedPtr<FMacBackBufferProducer>(new FMacBackBufferProducer());
		TWeakPtr<FMacBackBufferProducer>   Weak = Producer;

		AsyncTask(ENamedThreads::GameThread, [Weak]() {
			TSharedPtr<FMacBackBufferProducer> P = Weak.Pin();
			if (!P || !FSlateApplication::IsInitialized()) return;
			FSlateRenderer* Renderer = FSlateApplication::Get().GetRenderer();
			if (!Renderer) return;
			P->DelegateHandle = Renderer->OnBackBufferReadyToPresent()
				.AddSP(P.ToSharedRef(), &FMacBackBufferProducer::OnBackBufferReady);
			UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[BackBufferProducer] Registered OnBackBufferReadyToPresent delegate"));
		});

		return Producer;
	}

	FMacBackBufferProducer::~FMacBackBufferProducer()
	{
		if (IsEngineExitRequested() || !DelegateHandle.IsValid())
		{
			return;
		}
		FDelegateHandle HandleCopy = DelegateHandle;
		AsyncTask(ENamedThreads::GameThread, [HandleCopy]() {
			if (FSlateApplication::IsInitialized())
			{
				if (FSlateRenderer* Renderer = FSlateApplication::Get().GetRenderer())
				{
					Renderer->OnBackBufferReadyToPresent().Remove(HandleCopy);
				}
			}
		});
	}

	FTextureRHIRef FMacBackBufferProducer::AcquireIntermediate(EPixelFormat Format, const FIntPoint& Extent)
	{
		check(IsInRenderingThread());

		FPoolSlot& Slot = Pool[NextSlotIndex];
		NextSlotIndex = (NextSlotIndex + 1) % kPoolSize;

		const bool bNeedsReallocate = !Slot.Texture.IsValid()
			|| Slot.Format != Format
			|| Slot.Extent != Extent;

		if (bNeedsReallocate)
		{
			FRHITextureCreateDesc Desc = FRHITextureCreateDesc::Create2D(
				TEXT("MacBackBufferIntermediate"),
				Extent.X, Extent.Y, Format)
				.SetFlags(ETextureCreateFlags::RenderTargetable | ETextureCreateFlags::ShaderResource);
			Slot.Texture = RHICreateTexture(Desc);
			Slot.Format = Format;
			Slot.Extent = Extent;
		}

		return Slot.Texture;
	}

	void FMacBackBufferProducer::OnBackBufferReady(SWindow& SlateWindow, const FTextureRHIRef& FrameBuffer)
	{
		if (!FrameBuffer.IsValid() || !IsInRenderingThread())
		{
			return;
		}

		const FRHITextureDesc& SrcDesc = FrameBuffer->GetDesc();
		const EPixelFormat     Format = SrcDesc.Format;
		const FIntPoint        Extent = SrcDesc.Extent;
		const uint64           Flags  = (uint64)SrcDesc.Flags;

		// One-time + periodic diagnostic. On the first frame, on any format/extent
		// change (e.g. window resize), and every 600 frames thereafter — gives us
		// a permanent paper trail when testing on different Mac chips.
		const bool bFormatOrExtentChanged = (LastLoggedFormat != Format)
			|| (LastLoggedExtent != Extent)
			|| (LastLoggedFlags != Flags);
		const bool bShouldLog = (FrameCounter == 0)
			|| bFormatOrExtentChanged
			|| ((FrameCounter % 600) == 0);

		if (bShouldLog)
		{
			UE_LOG(LogPixelStreaming2NativeMac, Log,
				TEXT("[BackBufferProducer] frame=%llu fmt=%d (%s) size=%dx%d flags=0x%llx window='%s' frames_with_errors=%llu"),
				FrameCounter, (int32)Format, FormatName(Format),
				Extent.X, Extent.Y, Flags,
				*SlateWindow.GetTitle().ToString(),
				ErrorCounter);
			LastLoggedFormat = Format;
			LastLoggedExtent = Extent;
			LastLoggedFlags = Flags;
		}

		// Acquire an intermediate from the pool matching the backbuffer's format +
		// dimensions. Pool reallocates on format/dimension change (e.g. resize).
		// Same format means CopyTexture is a hardware blit (no shader, no SRV
		// requirement on src — which is critical because Mac backbuffers don't
		// have SRV).
		FTextureRHIRef Intermediate = AcquireIntermediate(Format, Extent);
		if (!Intermediate.IsValid())
		{
			++ErrorCounter;
			UE_LOG(LogPixelStreaming2NativeMac, Error,
				TEXT("[BackBufferProducer] AcquireIntermediate failed (fmt=%d size=%dx%d) — frame dropped"),
				(int32)Format, Extent.X, Extent.Y);
			++FrameCounter;
			return;
		}

		FRHICommandListImmediate& RHICmdList = FRHICommandListExecutor::GetImmediateCommandList();
		RHICmdList.Transition(FRHITransitionInfo(FrameBuffer, ERHIAccess::Unknown, ERHIAccess::CopySrc));
		RHICmdList.Transition(FRHITransitionInfo(Intermediate, ERHIAccess::Unknown, ERHIAccess::CopyDest));
		RHICmdList.CopyTexture(FrameBuffer, Intermediate, FRHICopyTextureInfo{});
		RHICmdList.Transition(FRHITransitionInfo(Intermediate, ERHIAccess::CopyDest, ERHIAccess::SRVMask));

		// Push to downstream. FVideoCapturer (Epic's) subscribed via OnFramePushed
		// runs the multi-format I420 conversion.
		PushFrame(FPixelCaptureInputFrameRHI(Intermediate));
		++FrameCounter;
	}
} // namespace UE::PixelStreaming2NativeMac
