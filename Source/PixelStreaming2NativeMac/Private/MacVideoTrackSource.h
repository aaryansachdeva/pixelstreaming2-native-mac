// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs
//
// MacVideoTrackSource — webrtc::VideoTrackSourceInterface our streamer feeds frames into.
// Inherits rtc::AdaptedVideoTrackSource which provides the broadcaster + sink-attach
// machinery. We just call OnFrame(VideoFrame) to fan out to all attached sinks (which
// in our case is the encoder we plugged into the PCF).

#pragma once

#include "CoreMinimal.h"

THIRD_PARTY_INCLUDES_START
#include "api/scoped_refptr.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_frame.h"
#include "media/base/adapted_video_track_source.h"
THIRD_PARTY_INCLUDES_END

namespace UE::PixelStreaming2NativeMac
{
	class FMacVideoTrackSource : public rtc::AdaptedVideoTrackSource
	{
	public:
		static rtc::scoped_refptr<FMacVideoTrackSource> Create()
		{
			return rtc::make_ref_counted<FMacVideoTrackSource>();
		}

		FMacVideoTrackSource() = default;
		~FMacVideoTrackSource() override = default;

		// Push a pre-built webrtc::VideoFrame.
		void PushFrame(const webrtc::VideoFrame& Frame)
		{
			OnFrame(Frame); // protected method from base — broadcasts to all sinks
		}

		// Convenience: push an I420 buffer with auto-generated timestamp.
		void PushI420(const rtc::scoped_refptr<webrtc::I420Buffer>& Buffer)
		{
			if (!Buffer) return;
			const int64_t TimestampUs = rtc::TimeMicros();
			webrtc::VideoFrame Frame = webrtc::VideoFrame::Builder()
				.set_video_frame_buffer(Buffer)
				.set_timestamp_us(TimestampUs)
				.set_rotation(webrtc::kVideoRotation_0)
				.build();
			PushFrame(Frame);
		}

		// webrtc::VideoTrackSourceInterface overrides
		SourceState state() const override { return kLive; }
		bool remote() const override { return false; }
		bool is_screencast() const override { return false; }
		absl::optional<bool> needs_denoising() const override { return absl::nullopt; }
	};
} // namespace UE::PixelStreaming2NativeMac
