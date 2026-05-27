// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#include "MacWebRTCPeer.h"
#include "MacVideoTrackSource.h"
#include "MacWebRTCFactory.h"
#include "NativeMacLogging.h"
#include "NativeMacSignaller.h"

#include "Async/Async.h"
#include "Blueprints/PixelStreaming2InputComponent.h"
#include "PixelStreaming2Common.h"

THIRD_PARTY_INCLUDES_START
#include "api/jsep.h"
#include "api/jsep_session_description.h"
THIRD_PARTY_INCLUDES_END

namespace UE::PixelStreaming2NativeMac
{
	// -------------------------------------------------------------------
	//  Observers — libwebrtc uses these one-shot observer objects to deliver
	//  CreateAnswer / SetLocal / SetRemote results.
	// -------------------------------------------------------------------

	class FCreateSDPObserver : public webrtc::CreateSessionDescriptionObserver
	{
	public:
		using FOnSuccess = std::function<void(std::unique_ptr<webrtc::SessionDescriptionInterface>)>;
		using FOnFailure = std::function<void(webrtc::RTCError)>;

		static rtc::scoped_refptr<FCreateSDPObserver> Create(FOnSuccess&& OnSuc, FOnFailure&& OnFail)
		{
			return rtc::make_ref_counted<FCreateSDPObserver>(std::move(OnSuc), std::move(OnFail));
		}

		FCreateSDPObserver(FOnSuccess&& InSuc, FOnFailure&& InFail)
			: SuccessFn(std::move(InSuc)), FailureFn(std::move(InFail)) {}

		void OnSuccess(webrtc::SessionDescriptionInterface* Desc) override
		{
			if (SuccessFn) SuccessFn(std::unique_ptr<webrtc::SessionDescriptionInterface>(Desc));
		}
		void OnFailure(webrtc::RTCError Error) override
		{
			if (FailureFn) FailureFn(std::move(Error));
		}

	private:
		FOnSuccess SuccessFn;
		FOnFailure FailureFn;
	};

	class FSetSDPObserver : public webrtc::SetSessionDescriptionObserver
	{
	public:
		using FOnSuccess = std::function<void()>;
		using FOnFailure = std::function<void(webrtc::RTCError)>;

		static rtc::scoped_refptr<FSetSDPObserver> Create(FOnSuccess&& Suc, FOnFailure&& Fail)
		{
			return rtc::make_ref_counted<FSetSDPObserver>(std::move(Suc), std::move(Fail));
		}

		FSetSDPObserver(FOnSuccess&& InSuc, FOnFailure&& InFail)
			: SuccessFn(std::move(InSuc)), FailureFn(std::move(InFail)) {}

		void OnSuccess() override { if (SuccessFn) SuccessFn(); }
		void OnFailure(webrtc::RTCError Error) override { if (FailureFn) FailureFn(std::move(Error)); }

	private:
		FOnSuccess SuccessFn;
		FOnFailure FailureFn;
	};

	// -------------------------------------------------------------------
	//  Peer lifecycle
	// -------------------------------------------------------------------

	FMacWebRTCPeer::FMacWebRTCPeer(
		const FString& InPlayerId,
		TSharedRef<FNativeMacSignaller> InSignaller,
		TWeakPtr<IPixelStreaming2InputHandler> InInputHandler)
		: PlayerId(InPlayerId)
		, Signaller(InSignaller)
		, InputHandlerWeak(InInputHandler)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log,
			TEXT("[Peer %s] FMacWebRTCPeer ctor — handler_valid=%d"),
			*PlayerId, InInputHandler.IsValid() ? 1 : 0);
	}

	FMacWebRTCPeer::~FMacWebRTCPeer()
	{
		if (DataChannel)
		{
			DataChannel->UnregisterObserver();
			DataChannel = nullptr;
		}
		if (PeerConnection)
		{
			PeerConnection->Close();
			PeerConnection = nullptr;
		}
	}

	bool FMacWebRTCPeer::Initialize(const TArray<FString>& IceServerURLs,
	                                 rtc::scoped_refptr<FMacVideoTrackSource> InVideoSource)
	{
		FMacWebRTCFactory* Factory = FMacWebRTCFactory::Get();
		if (!Factory || !Factory->GetFactory())
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("[Peer %s] No PeerConnectionFactory"), *PlayerId);
			return false;
		}

		webrtc::PeerConnectionInterface::RTCConfiguration Config;
		Config.sdp_semantics = webrtc::SdpSemantics::kUnifiedPlan;
		Config.bundle_policy = webrtc::PeerConnectionInterface::kBundlePolicyMaxBundle;
		Config.rtcp_mux_policy = webrtc::PeerConnectionInterface::kRtcpMuxPolicyRequire;
		Config.candidate_network_policy = webrtc::PeerConnectionInterface::kCandidateNetworkPolicyAll;

		for (const FString& URL : IceServerURLs)
		{
			webrtc::PeerConnectionInterface::IceServer Server;
			Server.urls.push_back(TCHAR_TO_UTF8(*URL));
			Config.servers.push_back(std::move(Server));
		}

		webrtc::PeerConnectionDependencies Deps(this);

		auto Result = Factory->GetFactory()->CreatePeerConnectionOrError(Config, std::move(Deps));
		if (!Result.ok())
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("[Peer %s] CreatePeerConnectionOrError failed: %s"),
				*PlayerId, *FString(Result.error().message()));
			return false;
		}
		PeerConnection = Result.MoveValue();

		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Peer %s] PeerConnection created"), *PlayerId);

		// Add video sender. AddTrack is the more reliable API than AddTransceiver here —
		// it creates a sender properly attached to a media stream (so the answer SDP
		// gets a=sendonly + a=msid:...). With AddTransceiver(kSendOnly, init) we were
		// getting a=inactive in the answer because the transceiver wasn't being matched
		// to the offer's m-line in the way libwebrtc expects.
		if (InVideoSource)
		{
			std::string TrackLabel = std::string("video_") + TCHAR_TO_UTF8(*PlayerId);
			std::string StreamLabel = std::string("stream_") + TCHAR_TO_UTF8(*PlayerId);
			VideoTrack = Factory->GetFactory()->CreateVideoTrack(TrackLabel, InVideoSource.get());
			if (VideoTrack)
			{
				auto AddRes = PeerConnection->AddTrack(VideoTrack, { StreamLabel });
				if (AddRes.ok())
				{
					UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Peer %s] Video track added via AddTrack"), *PlayerId);
				}
				else
				{
					UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("[Peer %s] AddTrack failed: %s"),
						*PlayerId, *FString(AddRes.error().message()));
				}
			}
			else
			{
				UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("[Peer %s] CreateVideoTrack returned null"), *PlayerId);
			}
		}

		// MILESTONE 5: add audio sender here.

		return true;
	}

	bool FMacWebRTCPeer::IsConnected() const
	{
		if (!PeerConnection) return false;
		auto State = PeerConnection->peer_connection_state();
		return State == webrtc::PeerConnectionInterface::PeerConnectionState::kConnected;
	}

	// -------------------------------------------------------------------
	//  Signaller → Peer
	// -------------------------------------------------------------------

	void FMacWebRTCPeer::OnRemoteOffer(const FString& Sdp)
	{
		if (!PeerConnection) return;

		webrtc::SdpParseError Err;
		auto Desc = webrtc::CreateSessionDescription(webrtc::SdpType::kOffer, TCHAR_TO_UTF8(*Sdp), &Err);
		if (!Desc)
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("[Peer %s] Failed to parse offer SDP: %s"),
				*PlayerId, *FString(Err.description.c_str()));
			return;
		}

		TWeakPtr<FMacWebRTCPeer> WeakSelf = AsShared();
		auto Observer = FSetSDPObserver::Create(
			[WeakSelf]() {
				if (auto Self = WeakSelf.Pin())
				{
					UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Peer %s] SetRemoteDescription OK — creating answer"), *Self->PlayerId);
					Self->CreateAnswerAndSend();
				}
			},
			[WeakSelf](webrtc::RTCError E) {
				if (auto Self = WeakSelf.Pin())
				{
					UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("[Peer %s] SetRemoteDescription failed: %s"),
						*Self->PlayerId, *FString(E.message()));
				}
			});

		PeerConnection->SetRemoteDescription(Observer.get(), Desc.release());
	}

	void FMacWebRTCPeer::CreateAnswerAndSend()
	{
		TWeakPtr<FMacWebRTCPeer> WeakSelf = AsShared();
		auto Observer = FCreateSDPObserver::Create(
			[WeakSelf](std::unique_ptr<webrtc::SessionDescriptionInterface> Answer) {
				auto Self = WeakSelf.Pin();
				if (!Self || !Self->PeerConnection) return;

				std::string SdpStr;
				Answer->ToString(&SdpStr);
				FString SdpFString = UTF8_TO_TCHAR(SdpStr.c_str());

				auto SetLocalObserver = FSetSDPObserver::Create(
					[WeakSelf, SdpFString]() {
						auto S = WeakSelf.Pin();
						if (!S) return;
						UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Peer %s] SetLocalDescription OK — sending answer (len=%d)"),
							*S->PlayerId, SdpFString.Len());
						S->Signaller->SendAnswer(S->PlayerId, SdpFString);
					},
					[WeakSelf](webrtc::RTCError E) {
						if (auto S = WeakSelf.Pin())
						{
							UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("[Peer %s] SetLocalDescription failed: %s"),
								*S->PlayerId, *FString(E.message()));
						}
					});
				Self->PeerConnection->SetLocalDescription(SetLocalObserver.get(), Answer.release());
			},
			[WeakSelf](webrtc::RTCError E) {
				if (auto S = WeakSelf.Pin())
				{
					UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("[Peer %s] CreateAnswer failed: %s"),
						*S->PlayerId, *FString(E.message()));
				}
			});

		webrtc::PeerConnectionInterface::RTCOfferAnswerOptions Opts;
		PeerConnection->CreateAnswer(Observer.get(), Opts);
	}

	void FMacWebRTCPeer::OnRemoteIceCandidate(const FString& Sdp, int32 SdpMLineIndex, const FString& SdpMid)
	{
		if (!PeerConnection) return;
		webrtc::SdpParseError Err;
		std::unique_ptr<webrtc::IceCandidateInterface> Candidate(
			webrtc::CreateIceCandidate(TCHAR_TO_UTF8(*SdpMid), SdpMLineIndex, TCHAR_TO_UTF8(*Sdp), &Err));
		if (!Candidate)
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("[Peer %s] Failed to parse ICE candidate: %s"),
				*PlayerId, *FString(Err.description.c_str()));
			return;
		}
		PeerConnection->AddIceCandidate(std::move(Candidate),
			[PlayerIdCopy = PlayerId](webrtc::RTCError E) {
				if (!E.ok())
				{
					UE_LOG(LogPixelStreaming2NativeMac, Warning, TEXT("[Peer %s] AddIceCandidate failed: %s"),
						*PlayerIdCopy, *FString(E.message()));
				}
			});
	}

	void FMacWebRTCPeer::ForceKeyFrame()
	{
		// libwebrtc generates keyframes when SetVideoCodecPreferences requests, or via
		// RtpSenderInterface::SetParameters. Real impl in Milestone 4 when senders exist.
	}

	// -------------------------------------------------------------------
	//  PeerConnectionObserver — libwebrtc → us
	// -------------------------------------------------------------------

	void FMacWebRTCPeer::OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState NewState)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Peer %s] Signaling state: %d"), *PlayerId, (int32)NewState);
	}

	void FMacWebRTCPeer::OnIceConnectionChange(webrtc::PeerConnectionInterface::IceConnectionState NewState)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Peer %s] ICE connection state: %d"), *PlayerId, (int32)NewState);
	}

	void FMacWebRTCPeer::OnConnectionChange(webrtc::PeerConnectionInterface::PeerConnectionState NewState)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Peer %s] Peer connection state: %d"), *PlayerId, (int32)NewState);
	}

	void FMacWebRTCPeer::OnIceCandidate(const webrtc::IceCandidateInterface* Candidate)
	{
		if (!Candidate) return;
		SendLocalIceCandidate(Candidate);
	}

	void FMacWebRTCPeer::SendLocalIceCandidate(const webrtc::IceCandidateInterface* Candidate)
	{
		std::string Sdp;
		Candidate->ToString(&Sdp);
		const int32 MLineIndex = Candidate->sdp_mline_index();
		const FString MidF = UTF8_TO_TCHAR(Candidate->sdp_mid().c_str());
		const FString SdpF = UTF8_TO_TCHAR(Sdp.c_str());

		// Signaller is thread-safe (uses IWebSocket which is itself thread-aware),
		// but we marshal to the game thread anyway because UE's logging from arbitrary
		// threads is dicey.
		TWeakPtr<FMacWebRTCPeer> WeakSelf = AsShared();
		AsyncTask(ENamedThreads::GameThread, [WeakSelf, SdpF, MLineIndex, MidF]() {
			if (auto Self = WeakSelf.Pin())
			{
				Self->Signaller->SendIceCandidate(Self->PlayerId, SdpF, MLineIndex, MidF);
			}
		});
	}

	void FMacWebRTCPeer::OnDataChannel(rtc::scoped_refptr<webrtc::DataChannelInterface> Channel)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Peer %s] Browser created DataChannel label='%s'"),
			*PlayerId, *FString(Channel->label().c_str()));
		// Take the first one — PS protocol uses a single "cirrus"/datachannel.
		// Real impl will care about labels; for now grab any.
		if (!DataChannel)
		{
			DataChannel = std::move(Channel);
			DataChannel->RegisterObserver(this);
		}
	}

	// -------------------------------------------------------------------
	//  DataChannelObserver — incoming descriptor / UIInteraction bytes
	// -------------------------------------------------------------------

	void FMacWebRTCPeer::OnStateChange()
	{
		if (!DataChannel) return;
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Peer %s] DataChannel state: %d"), *PlayerId, (int32)DataChannel->state());
	}

	void FMacWebRTCPeer::OnMessage(const webrtc::DataBuffer& Buffer)
	{
		// libwebrtc DataBuffer.data is rtc::CopyOnWriteBuffer holding bytes.
		const size_t Len = Buffer.data.size();

		// Guard against zero-byte messages — base FPixelStreaming2InputHandler::OnMessage
		// dereferences Buffer[0] without checking. A malformed peer could otherwise
		// SEGV the handler.
		if (Len == 0)
		{
			const uint64 N = ++DataChannelEmptyMessageCounter;
			if (N <= 5 || (N % 60) == 0)
			{
				UE_LOG(LogPixelStreaming2NativeMac, Warning,
					TEXT("[Peer %s] DataChannel: zero-byte message dropped (total=%llu)"), *PlayerId, N);
			}
			return;
		}

		const uint8_t* Ptr = Buffer.data.data();
		TArray<uint8> Bytes;
		Bytes.Append(Ptr, static_cast<int32>(Len));

		const uint8 MsgId = Bytes[0];
		const uint64 N = ++DataChannelMessageCounter;
		if (N <= 5 || (N % 300) == 0)
		{
			UE_LOG(LogPixelStreaming2NativeMac, Log,
				TEXT("[Peer %s] DataChannel msg #%llu id=%u len=%d (binary=%d)"),
				*PlayerId, N, MsgId, Bytes.Num(), Buffer.binary ? 1 : 0);
		}

		// Forward to the full InputHandler. It owns the protocol-decode + dispatch path
		// (mouse / kbd / touch / UIInteraction / Command / TextboxEntry). Marshalled
		// onto the game thread because FPixelStreaming2InputHandler accesses Slate
		// state — Slate is game-thread-only.
		if (TSharedPtr<IPixelStreaming2InputHandler> Handler = InputHandlerWeak.Pin())
		{
			TArray<uint8> BytesCopy = Bytes;
			FString PlayerIdCopy = PlayerId;
			TWeakPtr<IPixelStreaming2InputHandler> WeakHandler = Handler;
			AsyncTask(ENamedThreads::GameThread,
				[WeakHandler, PlayerIdCopy, BytesCopy = MoveTemp(BytesCopy)]() mutable {
					if (TSharedPtr<IPixelStreaming2InputHandler> H = WeakHandler.Pin())
					{
						H->OnMessage(PlayerIdCopy, MoveTemp(BytesCopy));
					}
					// If handler is gone, message is silently dropped — the peer is
					// tearing down. Not a bug, just race-induced.
				});
		}
		else
		{
			// No handler — log once per session so the symptom is visible without spam.
			const uint64 NoHandler = ++DataChannelNoHandlerCounter;
			if (NoHandler == 1)
			{
				UE_LOG(LogPixelStreaming2NativeMac, Warning,
					TEXT("[Peer %s] DataChannel message arrived but InputHandler is null — input won't work"),
					*PlayerId);
			}
		}
	}
} // namespace UE::PixelStreaming2NativeMac
