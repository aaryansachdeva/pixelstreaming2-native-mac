// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs
//
// MacWebRTCPeer — wraps a single webrtc::PeerConnection corresponding to one browser
// player. Implements every observer libwebrtc requires:
//   - PeerConnectionObserver (ICE state, track events, datachannel events)
//   - CreateSessionDescriptionObserver (CreateAnswer result)
//   - SetSessionDescriptionObserver (SetLocal/SetRemote result)
//   - DataChannelObserver (incoming messages, routed to FInputHandler::OnMessage)
//
// Threading: libwebrtc invokes our observer callbacks on its signalling thread.
// We don't touch UE-side state directly from there — we marshal to the game
// thread via AsyncTask before calling into FInputHandler.

#pragma once

#include "CoreMinimal.h"
#include "Templates/SharedPointer.h"
#include "IPixelStreaming2InputHandler.h"

THIRD_PARTY_INCLUDES_START
#include "api/peer_connection_interface.h"
#include "api/scoped_refptr.h"
#include "api/data_channel_interface.h"
THIRD_PARTY_INCLUDES_END

#include <atomic>
#include <string>

namespace UE::PixelStreaming2NativeMac
{
	class FNativeMacSignaller;
	class FMacVideoTrackSource;

	// All callbacks from libwebrtc are routed through this peer; events that need
	// to leave the libwebrtc threads (e.g. send a JSON over our signaller, dispatch
	// input to InputHandler) are marshalled here.
	class FMacWebRTCPeer
		: public webrtc::PeerConnectionObserver
		, public webrtc::DataChannelObserver
		, public TSharedFromThis<FMacWebRTCPeer>
	{
	public:
		FMacWebRTCPeer(
			const FString& InPlayerId,
			TSharedRef<FNativeMacSignaller> InSignaller,
			TWeakPtr<IPixelStreaming2InputHandler> InInputHandler);
		virtual ~FMacWebRTCPeer() override;

		// Create the underlying PeerConnection. Must be called once after construction.
		// Also creates a video track + transceiver fed by InVideoSource.
		bool Initialize(const TArray<FString>& IceServerURLs,
		                rtc::scoped_refptr<FMacVideoTrackSource> InVideoSource);

		// Plumbing called by FNativeMacStreamer when signaller delivers SDP/ICE.
		void OnRemoteOffer(const FString& Sdp);
		void OnRemoteIceCandidate(const FString& Sdp, int32 SdpMLineIndex, const FString& SdpMid);

		// Force a keyframe (called from streamer's ForceKeyFrame()).
		void ForceKeyFrame();

		const FString& GetPlayerId() const { return PlayerId; }
		bool IsConnected() const;

		// webrtc::PeerConnectionObserver
		void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState NewState) override;
		void OnAddStream(rtc::scoped_refptr<webrtc::MediaStreamInterface> Stream) override {}
		void OnRemoveStream(rtc::scoped_refptr<webrtc::MediaStreamInterface> Stream) override {}
		void OnDataChannel(rtc::scoped_refptr<webrtc::DataChannelInterface> Channel) override;
		void OnRenegotiationNeeded() override {}
		void OnIceConnectionChange(webrtc::PeerConnectionInterface::IceConnectionState NewState) override;
		void OnIceGatheringChange(webrtc::PeerConnectionInterface::IceGatheringState NewState) override {}
		void OnIceCandidate(const webrtc::IceCandidateInterface* Candidate) override;
		void OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState NewState) override;

		// webrtc::DataChannelObserver
		void OnStateChange() override;
		void OnMessage(const webrtc::DataBuffer& Buffer) override;

	private:
		// Phase helpers
		void CreateAnswerAndSend();
		void SendLocalIceCandidate(const webrtc::IceCandidateInterface* Candidate);

		FString                                       PlayerId;
		TSharedRef<FNativeMacSignaller>               Signaller;
		// Renamed to match the .mm code that uses InputHandlerWeak.Pin() — clearer
		// that this is a TWeakPtr and avoids the visual confusion of "InputHandler"
		// suggesting strong ownership.
		TWeakPtr<IPixelStreaming2InputHandler>        InputHandlerWeak;
		rtc::scoped_refptr<webrtc::PeerConnectionInterface> PeerConnection;
		rtc::scoped_refptr<webrtc::DataChannelInterface>    DataChannel;
		rtc::scoped_refptr<webrtc::VideoTrackInterface>     VideoTrack;

		// Diagnostic counters — DataChannel observer fires on libwebrtc's signaling
		// thread, so atomic for safe read from other threads (e.g. stats logger).
		std::atomic<uint64_t> DataChannelMessageCounter{ 0 };
		std::atomic<uint64_t> DataChannelEmptyMessageCounter{ 0 };
		std::atomic<uint64_t> DataChannelNoHandlerCounter{ 0 };
	};
} // namespace UE::PixelStreaming2NativeMac
