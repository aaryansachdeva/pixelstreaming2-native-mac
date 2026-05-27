// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#include "MacVTH264EncoderFactory.h"
#include "MacVTH264Encoder.h"
#include "NativeMacLogging.h"

namespace UE::PixelStreaming2NativeMac
{
	static webrtc::SdpVideoFormat BuildH264Format()
	{
		// profile_idc = 0x42 (Baseline), profile_iop = 0xe0 (constraint set bits),
		// level_idc = 0x1f (3.1). Universally-supported H264 profile across Chrome,
		// Safari, Firefox, Edge.
		webrtc::SdpVideoFormat::Parameters Params{
			{ "profile-level-id", "42e01f" },
			{ "packetization-mode", "1" },
			{ "level-asymmetry-allowed", "1" },
		};
		return webrtc::SdpVideoFormat("H264", Params);
	}

	FMacVTH264EncoderFactory::FMacVTH264EncoderFactory()
		: H264Format(BuildH264Format())
	{
	}

	std::vector<webrtc::SdpVideoFormat> FMacVTH264EncoderFactory::GetSupportedFormats() const
	{
		return { H264Format };
	}

	std::unique_ptr<webrtc::VideoEncoder> FMacVTH264EncoderFactory::CreateVideoEncoder(const webrtc::SdpVideoFormat& Format)
	{
		if (Format.name != "H264")
		{
			UE_LOG(LogPixelStreaming2NativeMac, Warning, TEXT("EncoderFactory asked for non-H264 codec '%s' — declining"), *FString(Format.name.c_str()));
			return nullptr;
		}
		return std::make_unique<FMacVTH264Encoder>(Format);
	}
} // namespace UE::PixelStreaming2NativeMac
