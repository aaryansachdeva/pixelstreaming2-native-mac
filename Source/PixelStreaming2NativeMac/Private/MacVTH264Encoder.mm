// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#include "MacVTH264Encoder.h"
#include "NativeMacLogging.h"

THIRD_PARTY_INCLUDES_START
#include "api/video/encoded_image.h"
#include "api/video/video_frame.h"
#include "api/video/video_frame_buffer.h"
#include "api/video/i420_buffer.h"
#include "modules/video_coding/include/video_error_codes.h"
THIRD_PARTY_INCLUDES_END

#include <algorithm>
#include <cstring>

namespace UE::PixelStreaming2NativeMac
{
	// Holds the originating webrtc::VideoFrame metadata across the VT callback boundary.
	// VT only gives us back our refcon, so we pack rtp_timestamp + capture time into a
	// heap-allocated EncodeContext, pass its pointer as refcon, then delete it in the
	// callback. No retain/release ARC dance because we own raw new/delete here.
	struct FEncodeContext
	{
		uint32_t RtpTimestamp;
		int64_t  CaptureTimeMs;
	};

	// -----------------------------------------------------------------------
	//  Lifecycle
	// -----------------------------------------------------------------------

	FMacVTH264Encoder::FMacVTH264Encoder(const webrtc::SdpVideoFormat& InFormat)
		: Format(InFormat)
	{
	}

	FMacVTH264Encoder::~FMacVTH264Encoder()
	{
		DestroySession();
	}

	void FMacVTH264Encoder::DestroySession()
	{
		// Note: do NOT touch bShuttingDown here. DestroySession is also called from
		// CreateOrRecreateSession (resolution change, init-after-release reuse) where
		// we WANT subsequent Encode calls to succeed against the freshly-created
		// session. Setting bShuttingDown=true here would poison the recreate path —
		// every Encode would see the flag and drop with "encoder is shutting down",
		// which caused a 100% drop / dark-frame bug in an earlier build.
		// bShuttingDown is set only by Release() — the genuine encoder-shutdown path.
		if (Session)
		{
			VTCompressionSessionCompleteFrames(Session, kCMTimeInvalid);
			VTCompressionSessionInvalidate(Session);
			CFRelease(Session);
			Session = nullptr;
		}
	}

	// -----------------------------------------------------------------------
	//  webrtc::VideoEncoder interface
	// -----------------------------------------------------------------------

	int32_t FMacVTH264Encoder::InitEncode(const webrtc::VideoCodec* Codec, const Settings& EncSettings)
	{
		if (!Codec)
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("InitEncode: null codec descriptor"));
			return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
		}

		const int32 W = static_cast<int32>(Codec->width);
		const int32 H = static_cast<int32>(Codec->height);
		const int32 Bps = std::max<int32>(100'000, static_cast<int32>(Codec->startBitrate) * 1000);
		const int32 F = std::max<int32>(15, static_cast<int32>(Codec->maxFramerate));

		// Refuse degenerate dimensions instead of crashing VT downstream.
		if (W <= 0 || H <= 0 || W > 8192 || H > 8192)
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error,
				TEXT("InitEncode: bad dimensions %dx%d (rejected — VT would crash)"), W, H);
			return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
		}

		// Reset shutdown flag in case we're being reused after a prior Release.
		bShuttingDown.store(false, std::memory_order_release);

		// Note: %hs not %s — Format.name is std::string (narrow), UE 5.7's format
		// sanitizer is strict about TCHAR* vs char* mismatch.
		UE_LOG(LogPixelStreaming2NativeMac, Log,
			TEXT("InitEncode: %dx%d @ %dfps target %d kbps codec=%hs payload=%s"),
			W, H, F, Bps / 1000,
			Format.name.c_str(),
			Codec->codecType == webrtc::kVideoCodecH264 ? TEXT("H264") : TEXT("?"));

		return CreateOrRecreateSession(W, H, Bps, F)
			? WEBRTC_VIDEO_CODEC_OK
			: WEBRTC_VIDEO_CODEC_ERROR;
	}

	int32_t FMacVTH264Encoder::RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback* InCallback)
	{
		// Release semantics so VT-thread sees the new pointer before any subsequent
		// HandleEncodedSample call (which uses acquire load).
		Callback.store(InCallback, std::memory_order_release);
		UE_LOG(LogPixelStreaming2NativeMac, Verbose,
			TEXT("RegisterEncodeCompleteCallback: %p"), (void*)InCallback);
		return WEBRTC_VIDEO_CODEC_OK;
	}

	int32_t FMacVTH264Encoder::Release()
	{
		// Set the shutdown flag BEFORE Invalidate so any in-flight VT callback that
		// fires concurrently sees it and short-circuits. CompleteFrames + Invalidate
		// in DestroySession() will block until pending callbacks return, but the
		// flag is belt-and-suspender for a thread that's mid-callback right as we enter.
		bShuttingDown.store(true, std::memory_order_release);

		const uint64_t Submitted = SubmittedFrameCounter.load();
		const uint64_t Emitted = EmittedFrameCounter.load();
		const uint64_t Dropped = DroppedFrameCounter.load();
		const uint64_t Errors = EncodeErrorCounter.load();
		UE_LOG(LogPixelStreaming2NativeMac, Log,
			TEXT("Release: lifetime stats submitted=%llu emitted=%llu dropped=%llu errors=%llu empty_annexb=%llu session_recreates=%llu"),
			Submitted, Emitted, Dropped, Errors,
			EmptyAnnexBCounter.load(), SessionRecreateCounter.load());

		DestroySession();
		// Null after DestroySession so any callback that managed to slip through
		// (it shouldn't — Invalidate blocks until pending callbacks return) sees null.
		Callback.store(nullptr, std::memory_order_release);
		return WEBRTC_VIDEO_CODEC_OK;
	}

	int32_t FMacVTH264Encoder::Encode(const webrtc::VideoFrame& Frame, const std::vector<webrtc::VideoFrameType>* FrameTypes)
	{
		const uint64_t SubmittedThisCall = SubmittedFrameCounter.fetch_add(1, std::memory_order_relaxed) + 1;

		// Helper to count + log drops. Rate-limited: only logs first 5 drops + every
		// 60th after, so a persistent failure shows up without spamming the log.
		auto Drop = [&](const TCHAR* Reason) -> int32_t
		{
			const uint64_t N = DroppedFrameCounter.fetch_add(1, std::memory_order_relaxed) + 1;
			if (N <= 5 || (N % 60) == 0)
			{
				UE_LOG(LogPixelStreaming2NativeMac, Warning,
					TEXT("Encode: dropped frame #%llu (total drops=%llu): %s"),
					SubmittedThisCall, N, Reason);
			}
			return WEBRTC_VIDEO_CODEC_ERROR;
		};

		if (bShuttingDown.load(std::memory_order_acquire))
		{
			return Drop(TEXT("encoder is shutting down"));
		}
		if (!Session)
		{
			return Drop(TEXT("session not initialized (got Encode before InitEncode)"));
		}

		rtc::scoped_refptr<webrtc::VideoFrameBuffer> Buffer = Frame.video_frame_buffer();
		if (!Buffer)
		{
			return Drop(TEXT("VideoFrame has null buffer"));
		}

		// On the first frame, log everything we know about what came in. Massively
		// useful when diagnosing cross-Mac issues — chip differences usually show
		// up as a buffer-type or stride mismatch on frame 1.
		if (SubmittedThisCall == 1)
		{
			const TCHAR* TypeStr = TEXT("?");
			switch (Buffer->type())
			{
				case webrtc::VideoFrameBuffer::Type::kI420:   TypeStr = TEXT("I420"); break;
				case webrtc::VideoFrameBuffer::Type::kI420A:  TypeStr = TEXT("I420A"); break;
				case webrtc::VideoFrameBuffer::Type::kI444:   TypeStr = TEXT("I444"); break;
				case webrtc::VideoFrameBuffer::Type::kI422:   TypeStr = TEXT("I422"); break;
				case webrtc::VideoFrameBuffer::Type::kI010:   TypeStr = TEXT("I010"); break;
				case webrtc::VideoFrameBuffer::Type::kNV12:   TypeStr = TEXT("NV12"); break;
				case webrtc::VideoFrameBuffer::Type::kNative: TypeStr = TEXT("Native"); break;
				default: break;
			}
			UE_LOG(LogPixelStreaming2NativeMac, Log,
				TEXT("Encode: first frame size=%dx%d buffer_type=%s rotation=%d rtp_ts=%u capture_ms=%lld"),
				Buffer->width(), Buffer->height(), TypeStr,
				(int32)Frame.rotation(), Frame.timestamp(), (long long)Frame.render_time_ms());
		}

		CVPixelBufferRef OwnedPixelBuffer = nullptr;

		// Two input paths:
		//
		// 1) Native CVPixelBuffer (zero-copy preferred). M11 task wires this up —
		//    when MacBackBufferProducer pushes IOSurface-backed frames directly,
		//    buffer type will be kNative and we extract the CVPixelBufferRef from
		//    our custom MacNativeBufferAdapter subclass.
		//
		// 2) I420 from libwebrtc / FPixelCaptureCapturerRHIToI420* (always works).
		//    CPU-convert to NV12 CVPixelBuffer here. ~5-10ms at 1080p. Falls away
		//    once M11 lands.
		if (Buffer->type() == webrtc::VideoFrameBuffer::Type::kNative)
		{
			// TODO M11: extract CVPixelBuffer from MacNativeBufferAdapter.
			UE_LOG(LogPixelStreaming2NativeMac, Verbose,
				TEXT("Encoder got kNative buffer but extraction not implemented yet — falling back to ToI420"));
			Buffer = Buffer->ToI420();
			if (!Buffer)
			{
				return Drop(TEXT("ToI420 returned null on kNative buffer"));
			}
		}

		if (Buffer->type() != webrtc::VideoFrameBuffer::Type::kI420)
		{
			Buffer = Buffer->ToI420();
			if (!Buffer)
			{
				return Drop(TEXT("ToI420 returned null on non-I420 buffer"));
			}
		}

		const webrtc::I420BufferInterface* I420 = Buffer->GetI420();
		if (!I420)
		{
			return Drop(TEXT("GetI420 returned null after ToI420"));
		}

		const int32 W = I420->width();
		const int32 H = I420->height();

		// Reject degenerate dimensions — VT crashes on 0x0 sessions; we'd never
		// recover. Also reject anything absurd (an upstream bug producing huge dims).
		if (W <= 0 || H <= 0 || W > 8192 || H > 8192)
		{
			return Drop(*FString::Printf(TEXT("bad I420 dimensions %dx%d"), W, H));
		}

		// Recreate session if resolution changed. Log it — resolution changes are rare
		// but when they happen we want a paper trail (window resize, fullscreen toggle).
		if (W != Width || H != Height)
		{
			const int32 OldW = Width, OldH = Height;
			SessionRecreateCounter.fetch_add(1, std::memory_order_relaxed);
			UE_LOG(LogPixelStreaming2NativeMac, Log,
				TEXT("Encode: dimension change %dx%d → %dx%d, recreating VT session (count=%llu)"),
				OldW, OldH, W, H, SessionRecreateCounter.load());
			if (!CreateOrRecreateSession(W, H, BitrateBps, Fps) || !Session)
			{
				return Drop(TEXT("session recreate failed"));
			}
		}

		// I420 → NV12 CVPixelBuffer
		NSDictionary* PixelAttrs = @{
			(NSString*)kCVPixelBufferIOSurfacePropertiesKey: @{},
			(NSString*)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
			(NSString*)kCVPixelBufferWidthKey: @(W),
			(NSString*)kCVPixelBufferHeightKey: @(H),
		};
		CVReturn CvErr = CVPixelBufferCreate(nullptr, W, H,
			kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
			(__bridge CFDictionaryRef)PixelAttrs, &OwnedPixelBuffer);
		if (CvErr != kCVReturnSuccess || !OwnedPixelBuffer)
		{
			return Drop(*FString::Printf(TEXT("CVPixelBufferCreate failed: %d"), CvErr));
		}

		const CVReturn LockErr = CVPixelBufferLockBaseAddress(OwnedPixelBuffer, 0);
		if (LockErr != kCVReturnSuccess)
		{
			CVPixelBufferRelease(OwnedPixelBuffer);
			return Drop(*FString::Printf(TEXT("CVPixelBufferLockBaseAddress failed: %d"), LockErr));
		}

		bool bConvertOk = true;
		{
			uint8_t* Y = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(OwnedPixelBuffer, 0));
			uint8_t* UV = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(OwnedPixelBuffer, 1));
			const size_t YStride = CVPixelBufferGetBytesPerRowOfPlane(OwnedPixelBuffer, 0);
			const size_t UVStride = CVPixelBufferGetBytesPerRowOfPlane(OwnedPixelBuffer, 1);

			// CoreVideo can return null plane pointers if the buffer is in an unexpected
			// state (memory pressure, invalid format). Guard before memcpy / we'd SEGV.
			if (!Y || !UV || YStride < (size_t)W || UVStride < (size_t)W)
			{
				bConvertOk = false;
			}
			else
			{
				const int32 SrcYStride = I420->StrideY();
				const int32 SrcUStride = I420->StrideU();
				const int32 SrcVStride = I420->StrideV();
				const uint8_t* SrcY = I420->DataY();
				const uint8_t* SrcU = I420->DataU();
				const uint8_t* SrcV = I420->DataV();

				if (!SrcY || !SrcU || !SrcV || SrcYStride < W || SrcUStride < W / 2 || SrcVStride < W / 2)
				{
					bConvertOk = false;
				}
				else
				{
					// Manual I420 → NV12: copy Y plane, interleave U and V.
					for (int32 row = 0; row < H; ++row)
					{
						std::memcpy(Y + row * YStride, SrcY + row * SrcYStride, W);
					}
					for (int32 row = 0; row < H / 2; ++row)
					{
						uint8_t* DstRow = UV + row * UVStride;
						const uint8_t* SrcURow = SrcU + row * SrcUStride;
						const uint8_t* SrcVRow = SrcV + row * SrcVStride;
						for (int32 col = 0; col < W / 2; ++col)
						{
							DstRow[col * 2 + 0] = SrcURow[col];
							DstRow[col * 2 + 1] = SrcVRow[col];
						}
					}
				}
			}
		}
		CVPixelBufferUnlockBaseAddress(OwnedPixelBuffer, 0);

		if (!bConvertOk)
		{
			CVPixelBufferRelease(OwnedPixelBuffer);
			return Drop(TEXT("I420→NV12 convert failed (null planes or bad strides)"));
		}

		// Force keyframe if libwebrtc requested one.
		bool bWantsKeyframe = false;
		if (FrameTypes)
		{
			for (const auto& T : *FrameTypes)
			{
				if (T == webrtc::VideoFrameType::kVideoFrameKey) { bWantsKeyframe = true; break; }
			}
		}

		NSDictionary* FrameProps = nil;
		if (bWantsKeyframe)
		{
			FrameProps = @{(NSString*)kVTEncodeFrameOptionKey_ForceKeyFrame: (id)kCFBooleanTrue};
		}

		// Build the context the VT callback needs to stamp libwebrtc timestamps.
		auto* Ctx = new FEncodeContext{ Frame.timestamp(), Frame.render_time_ms() };

		const CMTime Pts = CMTimeMake(Frame.timestamp_us(), 1'000'000);
		const CMTime Duration = CMTimeMake(1, std::max<int32>(1, Fps));

		VTEncodeInfoFlags InfoFlags = 0;
		OSStatus St = VTCompressionSessionEncodeFrame(
			Session, OwnedPixelBuffer, Pts, Duration,
			(__bridge CFDictionaryRef)FrameProps,
			Ctx,
			&InfoFlags);

		CVPixelBufferRelease(OwnedPixelBuffer);

		if (St != noErr)
		{
			delete Ctx;
			const uint64_t N = EncodeErrorCounter.fetch_add(1, std::memory_order_relaxed) + 1;
			if (N <= 5 || (N % 60) == 0)
			{
				UE_LOG(LogPixelStreaming2NativeMac, Error,
					TEXT("VTCompressionSessionEncodeFrame failed: status=%d total_errors=%llu"),
					(int32)St, N);
			}
			DroppedFrameCounter.fetch_add(1, std::memory_order_relaxed);
			return WEBRTC_VIDEO_CODEC_ERROR;
		}
		return WEBRTC_VIDEO_CODEC_OK;
	}

	void FMacVTH264Encoder::SetRates(const RateControlParameters& Params)
	{
		const int32 NewBps = std::max<int32>(100'000, static_cast<int32>(Params.bitrate.get_sum_bps()));
		const int32 NewFps = std::max<int32>(15, static_cast<int32>(Params.framerate_fps));
		BitrateBps = NewBps;
		Fps = NewFps;

		if (Session)
		{
			VTSessionSetProperty(Session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@(NewBps));
			VTSessionSetProperty(Session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(NewFps));
		}
	}

	webrtc::VideoEncoder::EncoderInfo FMacVTH264Encoder::GetEncoderInfo() const
	{
		EncoderInfo Info;
		Info.implementation_name = "PixelstreamVTH264";
		Info.is_hardware_accelerated = true;
		Info.supports_native_handle = false; // will become true when M4 wires CVPixelBuffer native buffer
		Info.supports_simulcast = false;
		Info.requested_resolution_alignment = 16; // H264 macroblock
		Info.apply_alignment_to_all_simulcast_layers = false;
		Info.scaling_settings = ScalingSettings::kOff;
		Info.has_trusted_rate_controller = true;
		return Info;
	}

	// -----------------------------------------------------------------------
	//  VT session management
	// -----------------------------------------------------------------------

	bool FMacVTH264Encoder::CreateOrRecreateSession(int32 InWidth, int32 InHeight, int32 InBitrateBps, int32 InFps)
	{
		DestroySession();

		NSDictionary* ImageBufferAttrs = @{
			(NSString*)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
			(NSString*)kCVPixelBufferWidthKey: @(InWidth),
			(NSString*)kCVPixelBufferHeightKey: @(InHeight),
			(NSString*)kCVPixelBufferIOSurfacePropertiesKey: @{},
		};

		// Inner helper: try one create-and-configure pass with the given mode.
		// Returns true if Session is valid AND meets our acceptance criteria
		// (HW accel required when low-latency was requested; legacy mode accepts
		// either HW or SW). On false, the session is destroyed before returning.
		// Sets *bOutHWAccel to whether the resulting session reports HW acceleration.
		auto TryCreateConfiguredSession = [this, InWidth, InHeight, InBitrateBps, InFps, &ImageBufferAttrs]
			(bool bWantLowLatency, bool* bOutHWAccel) -> bool
		{
			*bOutHWAccel = false;

			NSDictionary* EncoderSpec = bWantLowLatency
				? @{(NSString*)kVTVideoEncoderSpecification_EnableLowLatencyRateControl: @YES}
				: nil;

			OSStatus St = VTCompressionSessionCreate(
				/*allocator=*/nullptr,
				InWidth, InHeight,
				kCMVideoCodecType_H264,
				(__bridge CFDictionaryRef)EncoderSpec,
				(__bridge CFDictionaryRef)ImageBufferAttrs,
				/*compressedDataAllocator=*/nullptr,
				&FMacVTH264Encoder::VTOutputCallback,
				/*outputCallbackRefCon=*/this,
				&Session);

			if (St != noErr || !Session)
			{
				UE_LOG(LogPixelStreaming2NativeMac, Warning,
					TEXT("VTCompressionSessionCreate failed (low_latency=%d, status=%d)"),
					bWantLowLatency ? 1 : 0, (int32)St);
				Session = nullptr;
				return false;
			}

			// Common properties — port of CustomH264Encoder.swift defaults.
			VTSessionSetProperty(Session, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_ConstrainedBaseline_AutoLevel);
			VTSessionSetProperty(Session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
			VTSessionSetProperty(Session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
			VTSessionSetProperty(Session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@(InBitrateBps));
			VTSessionSetProperty(Session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(InFps));
			VTSessionSetProperty(Session, kVTCompressionPropertyKey_H264EntropyMode, kVTH264EntropyMode_CABAC);

			// Keyframe interval: legacy path needs 1-sec IDR cadence for the standard
			// loss-recovery story. Low-latency path spreads refresh bits across the GOP,
			// so we can stretch IDRs to 5s.
			const int32 KeyframeInterval = bWantLowLatency ? (InFps * 5) : InFps;
			VTSessionSetProperty(Session, kVTCompressionPropertyKey_MaxKeyFrameInterval,
				(__bridge CFNumberRef)@(KeyframeInterval));

			if (bWantLowLatency)
			{
				// Quality floor — encoder degrades QP up to 51 rather than drop frames.
				// Property only honored by the low-latency path.
				VTSessionSetProperty(Session, kVTCompressionPropertyKey_MaxAllowedFrameQP,
					(__bridge CFNumberRef)@(51));
			}

			VTCompressionSessionPrepareToEncodeFrames(Session);

			// Query whether we got HW acceleration. Note: the low-latency encoder on
			// some chips (observed: M4 base) reports NO even though the legacy encoder
			// on the same chip reports YES. That's why we accept-or-retry below.
			CFBooleanRef HWAccelRef = nullptr;
			const OSStatus QueryStatus = VTSessionCopyProperty(Session,
				kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
				nullptr, &HWAccelRef);
			*bOutHWAccel = (QueryStatus == noErr && HWAccelRef && CFBooleanGetValue(HWAccelRef));
			if (HWAccelRef) CFRelease(HWAccelRef);

			return true;
		};

		// Bounded retry: at most 2 attempts, no recursion, no risk of getting
		// stuck in a loop. Order:
		//   Attempt 1: low-latency H264 (frame-level smooth bitrate, FaceTime path)
		//   Attempt 2: legacy H264   (more chips report HW with this spec)
		// We swallow attempt 1 only if it lands in SW — HW dominates the smoothness
		// benefit on chips where the trade exists.
		constexpr int kMaxAttempts = 2;
		bool bHWAccel = false;
		bool bUsingLowLatency = false;
		bool bSessionUp = false;

		for (int Attempt = 0; Attempt < kMaxAttempts && !bSessionUp; ++Attempt)
		{
			const bool bTryLowLatency = (Attempt == 0);

			if (!TryCreateConfiguredSession(bTryLowLatency, &bHWAccel))
			{
				// Create itself failed for this mode. Loop will try the next.
				UE_LOG(LogPixelStreaming2NativeMac, Warning,
					TEXT("Encoder attempt %d/%d (low_latency=%d) — create failed, will try next mode"),
					Attempt + 1, kMaxAttempts, bTryLowLatency ? 1 : 0);
				continue;
			}

			// Acceptance rule: if we asked for low-latency and got software, throw
			// it away — the legacy path is more likely to give us HW on this chip.
			if (bTryLowLatency && !bHWAccel && Attempt + 1 < kMaxAttempts)
			{
				UE_LOG(LogPixelStreaming2NativeMac, Warning,
					TEXT("Encoder attempt %d/%d: low-latency session is SW-backed on this chip — destroying and retrying with legacy encoder for HW"),
					Attempt + 1, kMaxAttempts);
				DestroySession();
				continue;
			}

			// Accept this session.
			bUsingLowLatency = bTryLowLatency;
			bSessionUp = true;
		}

		if (!bSessionUp || !Session)
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error,
				TEXT("VTCompressionSessionCreate exhausted all %d attempts — encoder unavailable"), kMaxAttempts);
			Session = nullptr;
			return false;
		}

		Width = InWidth;
		Height = InHeight;
		BitrateBps = InBitrateBps;
		Fps = InFps;

		const int32 KeyframeInterval = bUsingLowLatency ? (InFps * 5) : InFps;
		UE_LOG(LogPixelStreaming2NativeMac, Log,
			TEXT("VT session created %dx%d @ %dfps, target %d kbps, hardware_accelerated=%s, rate_control=%s, keyframe_interval=%df"),
			InWidth, InHeight, InFps, InBitrateBps / 1000,
			bHWAccel ? TEXT("YES") : TEXT("NO (software fallback — expect higher CPU)"),
			bUsingLowLatency ? TEXT("LOW_LATENCY (frame-level, smooth)") : TEXT("LEGACY (GOP-level)"),
			KeyframeInterval);
		return true;
	}

	// -----------------------------------------------------------------------
	//  VT → libwebrtc callback
	// -----------------------------------------------------------------------

	void FMacVTH264Encoder::VTOutputCallback(void* Refcon, void* SourceFrameRefcon, OSStatus Status,
	                                          VTEncodeInfoFlags InfoFlags, CMSampleBufferRef SampleBuffer)
	{
		auto* Ctx = static_cast<FEncodeContext*>(SourceFrameRefcon);

		// Refcon (the encoder) must be valid — Apple's Invalidate guarantee should
		// ensure callbacks don't fire after the session goes away, but we still don't
		// dereference a null pointer. The Ctx is heap-allocated by us per-frame.
		if (!Refcon)
		{
			delete Ctx;
			return;
		}

		auto* Encoder = static_cast<FMacVTH264Encoder*>(Refcon);

		// Acquire load — pairs with the release store in DestroySession.
		if (Encoder->bShuttingDown.load(std::memory_order_acquire))
		{
			delete Ctx;
			return;
		}

		if (Status != noErr)
		{
			const uint64_t N = Encoder->EncodeErrorCounter.fetch_add(1, std::memory_order_relaxed) + 1;
			if (N <= 5 || (N % 60) == 0)
			{
				UE_LOG(LogPixelStreaming2NativeMac, Warning,
					TEXT("VT callback reported encode error: status=%d info_flags=0x%x total_errors=%llu"),
					(int32)Status, (unsigned)InfoFlags, N);
			}
			Encoder->DroppedFrameCounter.fetch_add(1, std::memory_order_relaxed);
			delete Ctx;
			return;
		}

		if (!SampleBuffer || !CMSampleBufferDataIsReady(SampleBuffer))
		{
			UE_LOG(LogPixelStreaming2NativeMac, Verbose,
				TEXT("VT callback: sample buffer null or not ready (frame dropped silently by VT)"));
			Encoder->DroppedFrameCounter.fetch_add(1, std::memory_order_relaxed);
			delete Ctx;
			return;
		}

		Encoder->HandleEncodedSample(SampleBuffer,
			Ctx ? Ctx->RtpTimestamp : 0,
			Ctx ? Ctx->CaptureTimeMs : 0);
		delete Ctx;
	}

	void FMacVTH264Encoder::HandleEncodedSample(CMSampleBufferRef SampleBuffer, uint32_t RtpTimestamp, int64_t CaptureTimeMs)
	{
		// Atomic acquire — pairs with the release store in Release / RegisterEncodeCompleteCallback.
		webrtc::EncodedImageCallback* LocalCallback = Callback.load(std::memory_order_acquire);
		if (!LocalCallback)
		{
			// Sample arrived after libwebrtc released us. Discard silently.
			return;
		}

		const bool bIsKeyframe = DetectKeyframe(SampleBuffer);

		std::vector<uint8_t> AnnexB;
		AnnexB.reserve(64 * 1024);
		ExtractAnnexB(SampleBuffer, bIsKeyframe, AnnexB);

		if (AnnexB.empty())
		{
			const uint64_t N = EmptyAnnexBCounter.fetch_add(1, std::memory_order_relaxed) + 1;
			if (N <= 5 || (N % 60) == 0)
			{
				UE_LOG(LogPixelStreaming2NativeMac, Warning,
					TEXT("VT produced sample with empty Annex-B output (keyframe=%d total=%llu)"),
					bIsKeyframe ? 1 : 0, N);
			}
			DroppedFrameCounter.fetch_add(1, std::memory_order_relaxed);
			return;
		}

		webrtc::EncodedImage Encoded;
		Encoded.SetEncodedData(webrtc::EncodedImageBuffer::Create(AnnexB.data(), AnnexB.size()));
		Encoded._encodedWidth = Width;
		Encoded._encodedHeight = Height;
		Encoded._frameType = bIsKeyframe ? webrtc::VideoFrameType::kVideoFrameKey : webrtc::VideoFrameType::kVideoFrameDelta;
		Encoded.SetTimestamp(RtpTimestamp);
		Encoded.capture_time_ms_ = CaptureTimeMs;
		Encoded.qp_ = 30; // approximate; VT doesn't easily expose per-frame QP

		webrtc::CodecSpecificInfo CodecInfo{};
		CodecInfo.codecType = webrtc::kVideoCodecH264;
		CodecInfo.codecSpecific.H264.packetization_mode = webrtc::H264PacketizationMode::NonInterleaved;

		const uint64_t N = EmittedFrameCounter.fetch_add(1, std::memory_order_relaxed) + 1;

		// Per-frame log for the first few frames so we know we're alive. Then summary
		// every 300 frames (~5 sec at 60fps) so we can spot frame-drop trends without
		// drowning the log.
		if (N <= 3)
		{
			UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("Encoder emitted frame #%llu size=%zu key=%d"),
				N, AnnexB.size(), bIsKeyframe ? 1 : 0);
		}
		else if ((N % 300) == 0)
		{
			const uint64_t Submitted = SubmittedFrameCounter.load();
			const uint64_t Dropped = DroppedFrameCounter.load();
			const uint64_t Errors = EncodeErrorCounter.load();
			const uint64_t Empty = EmptyAnnexBCounter.load();
			const double DropPct = Submitted ? (100.0 * Dropped / Submitted) : 0.0;
			UE_LOG(LogPixelStreaming2NativeMac, Log,
				TEXT("Encoder stats: submitted=%llu emitted=%llu dropped=%llu (%.1f%%) errors=%llu empty=%llu last_size=%zu key=%d"),
				Submitted, N, Dropped, DropPct, Errors, Empty, AnnexB.size(), bIsKeyframe ? 1 : 0);
		}

		webrtc::EncodedImageCallback::Result Result = LocalCallback->OnEncodedImage(Encoded, &CodecInfo);
		if (Result.error != webrtc::EncodedImageCallback::Result::OK)
		{
			// libwebrtc rejected the frame (rare — usually means peer connection
			// dropped or codec mismatch). Track it; if it persists, the stream is dead.
			const uint64_t RejectCount = DroppedFrameCounter.fetch_add(1, std::memory_order_relaxed) + 1;
			if (RejectCount <= 5 || (RejectCount % 60) == 0)
			{
				UE_LOG(LogPixelStreaming2NativeMac, Warning,
					TEXT("OnEncodedImage rejected (error=%d) — total=%llu"),
					(int32)Result.error, RejectCount);
			}
		}
	}

	// -----------------------------------------------------------------------
	//  Helpers
	// -----------------------------------------------------------------------

	bool FMacVTH264Encoder::DetectKeyframe(CMSampleBufferRef SampleBuffer)
	{
		CFArrayRef Atts = CMSampleBufferGetSampleAttachmentsArray(SampleBuffer, /*create=*/false);
		if (!Atts || CFArrayGetCount(Atts) == 0) return true;
		CFDictionaryRef First = (CFDictionaryRef)CFArrayGetValueAtIndex(Atts, 0);
		CFBooleanRef NotSync = (CFBooleanRef)CFDictionaryGetValue(First, kCMSampleAttachmentKey_NotSync);
		// Absence of NotSync attachment ⇒ this IS a sync (key) frame.
		return NotSync ? !CFBooleanGetValue(NotSync) : true;
	}

	void FMacVTH264Encoder::ExtractAnnexB(CMSampleBufferRef SampleBuffer, bool bIsKeyframe, std::vector<uint8_t>& OutBytes)
	{
		static const uint8_t StartCode[4] = { 0x00, 0x00, 0x00, 0x01 };

		// For keyframes, prepend SPS + PPS from the format description.
		if (bIsKeyframe)
		{
			CMFormatDescriptionRef Fmt = CMSampleBufferGetFormatDescription(SampleBuffer);
			if (Fmt)
			{
				size_t Count = 0;
				int32_t NalHeaderLen = 0;
				if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(Fmt, 0, nullptr, nullptr, &Count, &NalHeaderLen) == noErr)
				{
					for (size_t i = 0; i < Count; ++i)
					{
						const uint8_t* Ptr = nullptr;
						size_t Sz = 0;
						if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(Fmt, i, &Ptr, &Sz, nullptr, nullptr) == noErr && Ptr && Sz > 0)
						{
							OutBytes.insert(OutBytes.end(), StartCode, StartCode + 4);
							OutBytes.insert(OutBytes.end(), Ptr, Ptr + Sz);
						}
					}
				}
			}
		}

		// VT delivers slice data in length-prefixed AVCC format. Re-prefix each NAL with start codes.
		CMBlockBufferRef Block = CMSampleBufferGetDataBuffer(SampleBuffer);
		if (!Block) return;

		size_t TotalLen = 0;
		char* DataPtr = nullptr;
		if (CMBlockBufferGetDataPointer(Block, 0, nullptr, &TotalLen, &DataPtr) != noErr || !DataPtr) return;

		size_t Offset = 0;
		while (Offset + 4 <= TotalLen)
		{
			const uint8_t* P = reinterpret_cast<const uint8_t*>(DataPtr + Offset);
			const uint32_t Length = (uint32_t)P[0] << 24 | (uint32_t)P[1] << 16 | (uint32_t)P[2] << 8 | (uint32_t)P[3];
			Offset += 4;
			if (Length == 0 || Offset + Length > TotalLen) break;

			OutBytes.insert(OutBytes.end(), StartCode, StartCode + 4);
			OutBytes.insert(OutBytes.end(),
				reinterpret_cast<const uint8_t*>(DataPtr + Offset),
				reinterpret_cast<const uint8_t*>(DataPtr + Offset + Length));
			Offset += Length;
		}
	}
} // namespace UE::PixelStreaming2NativeMac
