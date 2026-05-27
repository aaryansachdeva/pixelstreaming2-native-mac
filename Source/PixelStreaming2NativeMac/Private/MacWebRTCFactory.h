// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs
//
// MacWebRTCFactory — singleton owner of the libwebrtc PeerConnectionFactory and its
// three required threads (network/worker/signalling). Survives streamer lifecycle
// and is shared across all per-player MacWebRTCPeer instances.
//
// Initialized lazily on first call to Get(). Threads are owned for the duration of
// the module — never explicitly stopped (they're idle when no peers exist).

#pragma once

#include "CoreMinimal.h"

THIRD_PARTY_INCLUDES_START
#include "api/peer_connection_interface.h"
#include "api/scoped_refptr.h"
#include "api/task_queue/task_queue_factory.h"
#include "modules/audio_device/include/audio_device.h"
#include "rtc_base/thread.h"
THIRD_PARTY_INCLUDES_END

#include <memory>

namespace UE::PixelStreaming2NativeMac
{
	class FMacWebRTCFactory
	{
	public:
		// Lazy singleton accessor. Returns nullptr if initialization failed.
		static FMacWebRTCFactory* Get();

		// Shut down the singleton (called from module shutdown).
		static void Shutdown();

		// The thing every per-player peer needs to create its PeerConnection.
		webrtc::PeerConnectionFactoryInterface* GetFactory() const { return Factory.get(); }

		// Threads (exposed for advanced uses; mostly the factory hides these).
		rtc::Thread* GetNetworkThread()  const { return NetworkThread.get(); }
		rtc::Thread* GetWorkerThread()   const { return WorkerThread.get(); }
		rtc::Thread* GetSignalingThread() const { return SignalingThread.get(); }

	private:
		FMacWebRTCFactory();
		~FMacWebRTCFactory();
		bool Initialize();

		static FMacWebRTCFactory* Singleton;

		std::unique_ptr<rtc::Thread> NetworkThread;
		std::unique_ptr<rtc::Thread> WorkerThread;
		std::unique_ptr<rtc::Thread> SignalingThread;

		std::unique_ptr<webrtc::TaskQueueFactory>      TaskQueueFactory;
		rtc::scoped_refptr<webrtc::AudioDeviceModule>  AudioDevice;
		rtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> Factory;
	};
} // namespace UE::PixelStreaming2NativeMac
