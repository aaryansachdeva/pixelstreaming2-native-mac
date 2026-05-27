// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs
//
// MacVTH264EncoderFactory — libwebrtc VideoEncoderFactory that advertises a single
// H264 Constrained Baseline 3.1 codec and hands out MacVTH264Encoder instances.
// Port of CustomH264EncoderFactory.swift.

#pragma once

THIRD_PARTY_INCLUDES_START
#include "api/video_codecs/video_encoder_factory.h"
#include "api/video_codecs/video_encoder.h"
#include "api/video_codecs/sdp_video_format.h"
THIRD_PARTY_INCLUDES_END

#include <memory>
#include <vector>

namespace UE::PixelStreaming2NativeMac
{
	class FMacVTH264EncoderFactory : public webrtc::VideoEncoderFactory
	{
	public:
		FMacVTH264EncoderFactory();
		virtual ~FMacVTH264EncoderFactory() override = default;

		std::vector<webrtc::SdpVideoFormat> GetSupportedFormats() const override;
		std::unique_ptr<webrtc::VideoEncoder> CreateVideoEncoder(const webrtc::SdpVideoFormat& Format) override;

	private:
		webrtc::SdpVideoFormat H264Format;
	};
} // namespace UE::PixelStreaming2NativeMac
