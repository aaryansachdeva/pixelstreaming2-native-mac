// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs
//
// MacVTH264Encoder — VideoToolbox-backed H264 encoder plugged into libwebrtc via
// webrtc::VideoEncoder. Port of a Swift prototype's H264 encoder design — the
// shape that proved VT-in-libwebrtc actually works on Apple Silicon.
//
// This bypasses libwebrtc's built-in H264 path (broken) and Epic's TVideoEncoder<
// FVideoResourceCPU> path (broken upstream due to PixelCapture flag bug). The
// resulting H264 stream is Annex-B with start codes; libwebrtc's H264 packetizer
// accepts that natively.
//
// Threading: libwebrtc calls Encode() on its encoder thread. VT calls back on its
// own thread. We synchronize via the per-frame refcon mechanism — no shared state
// access between threads.

#pragma once

#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <atomic>

THIRD_PARTY_INCLUDES_START
#include "api/video_codecs/video_encoder.h"
#include "api/video_codecs/sdp_video_format.h"
#include "modules/video_coding/include/video_codec_interface.h"
THIRD_PARTY_INCLUDES_END

namespace UE::PixelStreaming2NativeMac
{
	class FMacVTH264Encoder : public webrtc::VideoEncoder
	{
	public:
		explicit FMacVTH264Encoder(const webrtc::SdpVideoFormat& Format);
		virtual ~FMacVTH264Encoder() override;

		// webrtc::VideoEncoder
		int32_t InitEncode(const webrtc::VideoCodec* Codec, const Settings& Settings) override;
		int32_t RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback* Callback) override;
		int32_t Release() override;
		int32_t Encode(const webrtc::VideoFrame& Frame, const std::vector<webrtc::VideoFrameType>* FrameTypes) override;
		void    SetRates(const RateControlParameters& Parameters) override;
		EncoderInfo GetEncoderInfo() const override;

	private:
		bool   CreateOrRecreateSession(int32 InWidth, int32 InHeight, int32 InBitrateBps, int32 InFps);
		void   DestroySession();
		void   HandleEncodedSample(CMSampleBufferRef SampleBuffer, uint32_t RtpTimestamp, int64_t CaptureTimeMs);
		static void VTOutputCallback(void* Refcon, void* SourceFrameRefcon, OSStatus Status,
		                              VTEncodeInfoFlags InfoFlags, CMSampleBufferRef SampleBuffer);
		static void ExtractAnnexB(CMSampleBufferRef SampleBuffer, bool bIsKeyframe, std::vector<uint8_t>& OutBytes);
		static bool DetectKeyframe(CMSampleBufferRef SampleBuffer);

		webrtc::SdpVideoFormat       Format;
		// Atomic for VT-callback-thread vs libwebrtc-Release race. Apple's docs say
		// VTCompressionSessionInvalidate waits for in-flight callbacks before returning,
		// but defense in depth — if the guarantee ever bends (Mac OS update, driver
		// quirk), the worst we do is skip an output frame, not deref a freed callback.
		std::atomic<webrtc::EncodedImageCallback*> Callback{ nullptr };
		// Same race-prevention rationale.
		std::atomic<bool>           bShuttingDown{ false };
		VTCompressionSessionRef     Session = nullptr;

		int32 Width = 0;
		int32 Height = 0;
		int32 BitrateBps = 2'000'000;
		int32 Fps = 30;

		// Diagnostic counters — all atomic since VT callback fires on its own thread.
		// We log a summary every N frames so persistent failures are visible without
		// per-frame log spam.
		std::atomic<uint64_t> SubmittedFrameCounter{ 0 };   // libwebrtc -> us
		std::atomic<uint64_t> EmittedFrameCounter{ 0 };     // VT callback -> libwebrtc
		std::atomic<uint64_t> DroppedFrameCounter{ 0 };     // any drop reason
		std::atomic<uint64_t> EncodeErrorCounter{ 0 };      // VT returned non-noerr
		std::atomic<uint64_t> EmptyAnnexBCounter{ 0 };      // sample produced but no NALs
		std::atomic<uint64_t> SessionRecreateCounter{ 0 };  // dim/format change recreate
	};
} // namespace UE::PixelStreaming2NativeMac
