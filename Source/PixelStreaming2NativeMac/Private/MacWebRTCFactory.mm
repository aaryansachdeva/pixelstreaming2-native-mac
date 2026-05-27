// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#include "MacWebRTCFactory.h"
#include "MacVTH264EncoderFactory.h"
#include "NativeMacLogging.h"

THIRD_PARTY_INCLUDES_START
#include "api/create_peerconnection_factory.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/video_codecs/video_decoder_factory_template.h"
#include "api/video_codecs/video_decoder_factory_template_dav1d_adapter.h"
#include "api/video_codecs/video_decoder_factory_template_libvpx_vp8_adapter.h"
#include "api/video_codecs/video_decoder_factory_template_libvpx_vp9_adapter.h"
#include "api/video_codecs/video_decoder_factory_template_open_h264_adapter.h"
#include "api/task_queue/default_task_queue_factory.h"
#include "api/make_ref_counted.h"
#include "modules/audio_device/include/audio_device_default.h"
THIRD_PARTY_INCLUDES_END

namespace
{
	// libwebrtc's voice engine asserts adm() is non-null. AudioDeviceModule::Create()
	// is declared but not exported by UE's libwebrtc.a build — we have to provide our
	// own. AudioDeviceModuleDefault<T> from audio_device_default.h gives no-op
	// implementations for every pure virtual; we just inherit and we're done.
	// Replace with a real UE-Submix-backed ADM in Milestone 5.
	class FNoOpAudioDeviceModule
		: public webrtc::webrtc_impl::AudioDeviceModuleDefault<webrtc::AudioDeviceModule>
	{
	public:
		static rtc::scoped_refptr<FNoOpAudioDeviceModule> Create()
		{
			return rtc::make_ref_counted<FNoOpAudioDeviceModule>();
		}
	};
}

namespace UE::PixelStreaming2NativeMac
{
	FMacWebRTCFactory* FMacWebRTCFactory::Singleton = nullptr;

	FMacWebRTCFactory* FMacWebRTCFactory::Get()
	{
		if (!Singleton)
		{
			Singleton = new FMacWebRTCFactory();
			if (!Singleton->Initialize())
			{
				delete Singleton;
				Singleton = nullptr;
			}
		}
		return Singleton;
	}

	void FMacWebRTCFactory::Shutdown()
	{
		if (Singleton)
		{
			delete Singleton;
			Singleton = nullptr;
		}
	}

	FMacWebRTCFactory::FMacWebRTCFactory() = default;

	FMacWebRTCFactory::~FMacWebRTCFactory()
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("MacWebRTCFactory shutting down"));
		// Release the factory before threads — its destructor may post to them.
		Factory = nullptr;
		AudioDevice = nullptr;
		TaskQueueFactory.reset();
		if (SignalingThread) { SignalingThread->Stop(); SignalingThread.reset(); }
		if (WorkerThread)    { WorkerThread->Stop();    WorkerThread.reset(); }
		if (NetworkThread)   { NetworkThread->Stop();   NetworkThread.reset(); }
	}

	bool FMacWebRTCFactory::Initialize()
	{
		// libwebrtc threading model: three required threads, each running its own
		// SocketServer / message loop. The factory shares them with every
		// PeerConnection it creates.
		NetworkThread = rtc::Thread::CreateWithSocketServer();
		NetworkThread->SetName("Pixelstream-Network", nullptr);
		if (!NetworkThread->Start())
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("Failed to start NetworkThread"));
			return false;
		}

		WorkerThread = rtc::Thread::Create();
		WorkerThread->SetName("Pixelstream-Worker", nullptr);
		if (!WorkerThread->Start())
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("Failed to start WorkerThread"));
			return false;
		}

		SignalingThread = rtc::Thread::Create();
		SignalingThread->SetName("Pixelstream-Signaling", nullptr);
		if (!SignalingThread->Start())
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("Failed to start SignalingThread"));
			return false;
		}

		// libwebrtc's voice engine asserts adm() is non-null. Provide a no-op ADM
		// derived from AudioDeviceModuleDefault<T> — every pure virtual is
		// implemented as a no-op returning 0. ADM creation should happen on the
		// worker thread per libwebrtc convention. Replace with UE-Submix-backed
		// ADM in Milestone 5.
		TaskQueueFactory = webrtc::CreateDefaultTaskQueueFactory();

		WorkerThread->BlockingCall([this]() {
			AudioDevice = FNoOpAudioDeviceModule::Create();
		});

		if (!AudioDevice)
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("Failed to create dummy AudioDeviceModule"));
			return false;
		}

		// Build the PeerConnectionFactory:
		//  - audio: built-in Opus + dummy ADM.
		//  - video encoder: our VT-backed H264.
		//  - video decoder: built-in templates (we don't decode but factory needs one).
		using DecoderTemplate = webrtc::VideoDecoderFactoryTemplate<
			webrtc::LibvpxVp8DecoderTemplateAdapter,
			webrtc::LibvpxVp9DecoderTemplateAdapter,
			webrtc::OpenH264DecoderTemplateAdapter,
			webrtc::Dav1dDecoderTemplateAdapter>;

		Factory = webrtc::CreatePeerConnectionFactory(
			NetworkThread.get(),
			WorkerThread.get(),
			SignalingThread.get(),
			AudioDevice,
			webrtc::CreateBuiltinAudioEncoderFactory(),
			webrtc::CreateBuiltinAudioDecoderFactory(),
			std::make_unique<FMacVTH264EncoderFactory>(),
			std::make_unique<DecoderTemplate>(),
			/*audio_mixer=*/nullptr,
			/*audio_processing=*/nullptr);

		if (!Factory)
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("CreatePeerConnectionFactory returned null"));
			return false;
		}

		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("PeerConnectionFactory initialized with VT H264 encoder"));
		return true;
	}
} // namespace UE::PixelStreaming2NativeMac
