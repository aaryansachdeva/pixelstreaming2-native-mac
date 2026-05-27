// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#include "NativeMacStreamer.h"

#include "Blueprints/PixelStreaming2InputComponent.h"
#include "IPixelStreaming2InputModule.h"
#include "MacInputHandler.h"
#include "MacVideoTrackSource.h"
#include "MacWebRTCFactory.h"
#include "MacWebRTCPeer.h"
#include "NativeMacLogging.h"
#include "NativeMacSignaller.h"
#include "PixelCaptureBufferFormat.h"
#include "PixelCaptureBufferI420.h"
#include "PixelCaptureOutputFrameI420.h"
#include "PixelStreaming2Common.h"
#include "PixelStreaming2InputEnums.h"
#include "Serialization/MemoryReader.h"
#include "VideoCapturer.h"

THIRD_PARTY_INCLUDES_START
#include "api/video/i420_buffer.h"
THIRD_PARTY_INCLUDES_END

#include <cmath>
#include <cstring>

namespace UE::PixelStreaming2NativeMac
{
	FNativeMacStreamer::FNativeMacStreamer(const FString& InStreamerId)
		: StreamerId(InStreamerId)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("FNativeMacStreamer ctor id=%s"), *StreamerId);

		// M10: use our properly-initialized FMacInputHandler instead of the broken
		// IPixelStreaming2InputModule::CreateInputHandler() path. Our subclass sets the
		// data protocols in its ctor + registers all message handlers (mouse, keyboard,
		// touch, UIInteraction, command, textbox) — the setup the public CreateInputHandler
		// skips. See feedback-vanilla-inputhandler-no-protocols memory for full background.
		InputHandler = FMacInputHandler::Create();
		if (!InputHandler.IsValid())
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error,
				TEXT("FMacInputHandler::Create returned null — DataChannel input will not work"));
		}
		else
		{
			UE_LOG(LogPixelStreaming2NativeMac, Log,
				TEXT("FMacInputHandler attached — full input (mouse/kbd/touch + UIInteraction) enabled"));
		}
	}

	FNativeMacStreamer::~FNativeMacStreamer()
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("FNativeMacStreamer dtor id=%s"), *StreamerId);
		StopStreaming();
	}

	void FNativeMacStreamer::Initialize()
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("Initialize id=%s"), *StreamerId);
		// M10: full input is now handled by FMacInputHandler (set up in our ctor).
		// MacWebRTCPeer::OnMessage forwards raw DataChannel bytes to
		// InputHandler->OnMessage(SourceId, Buffer), which dispatches via our
		// registered handlers + base class queue → game-thread Tick → Slate.
	}

	void FNativeMacStreamer::SetStreamFPS(int32 InFramesPerSecond)
	{
		StreamFPS = InFramesPerSecond;
		UE_LOG(LogPixelStreaming2NativeMac, Verbose, TEXT("SetStreamFPS %d"), InFramesPerSecond);
	}

	int32 FNativeMacStreamer::GetStreamFPS() { return StreamFPS; }

	void FNativeMacStreamer::SetCoupleFramerate(bool bCouple)
	{
		bCoupleFramerate = bCouple;
	}

	void FNativeMacStreamer::SetVideoProducer(TSharedPtr<IPixelStreaming2VideoProducer> Input)
	{
		VideoProducer = Input;
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("SetVideoProducer (producer=%p, type=%s)"),
			Input.Get(), Input.IsValid() ? *Input->ToString() : TEXT("null"));

		// Lazy-init the FVideoCapturer (Epic's I420 conversion pipeline) and wire the
		// producer's OnFramePushed → our OnFrameCaptureComplete callback. The capturer
		// runs PixelCapture's multi-format orchestrator under the hood; we just listen
		// for completion and pull I420 buffers out.
		if (!FrameCapturer.IsValid())
		{
			FrameCapturer = UE::PixelStreaming2::FVideoCapturer::Create(/*bIsSRGB=*/false);
			if (FrameCapturer.IsValid())
			{
				CaptureCompleteHandle = FrameCapturer->OnFrameCaptured.AddSP(AsShared(), &FNativeMacStreamer::OnFrameCaptureComplete);
				UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("FrameCapturer created + OnFrameCaptured subscribed"));
			}
			else
			{
				UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("FVideoCapturer::Create returned null"));
				return;
			}
		}
		FrameCapturer->SetVideoProducer(Input);
	}

	TWeakPtr<IPixelStreaming2VideoProducer> FNativeMacStreamer::GetVideoProducer()
	{
		return VideoProducer;
	}

	void FNativeMacStreamer::AddAudioProducer(TSharedPtr<IPixelStreaming2AudioProducer> AudioProducer)
	{
		AudioProducers.Add(AudioProducer);
	}

	void FNativeMacStreamer::RemoveAudioProducer(TSharedPtr<IPixelStreaming2AudioProducer> AudioProducer)
	{
		AudioProducers.Remove(AudioProducer);
	}

	TArray<TWeakPtr<IPixelStreaming2AudioProducer>> FNativeMacStreamer::GetAudioProducers()
	{
		TArray<TWeakPtr<IPixelStreaming2AudioProducer>> Out;
		Out.Reserve(AudioProducers.Num());
		for (const auto& AP : AudioProducers)
		{
			Out.Add(AP);
		}
		return Out;
	}

	void FNativeMacStreamer::SetConnectionURL(const FString& InConnectionURL)
	{
		ConnectionURL = InConnectionURL;
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("SetConnectionURL %s"), *InConnectionURL);
	}

	FString FNativeMacStreamer::GetConnectionURL() { return ConnectionURL; }

	void FNativeMacStreamer::StartStreaming()
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("StartStreaming id=%s url=%s"), *StreamerId, *ConnectionURL);
		PreConnectionEvent.Broadcast(this);

		if (ConnectionURL.IsEmpty())
		{
			UE_LOG(LogPixelStreaming2NativeMac, Warning, TEXT("StartStreaming: ConnectionURL is empty — set -PixelStreamingURL or DefaultEngine.ini ConnectionURL"));
			return;
		}

		// Lazy-init the libwebrtc PeerConnectionFactory once. Singleton survives
		// streamer lifecycle and is reused across StartStreaming/StopStreaming cycles.
		if (!FMacWebRTCFactory::Get())
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("StartStreaming: MacWebRTCFactory init failed — aborting"));
			return;
		}

		// One video source per streamer — peers attach as sinks via libwebrtc broadcaster.
		VideoSource = FMacVideoTrackSource::Create();
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("VideoSource created"));

		// 30Hz test pattern (animated gradient) — proves end-to-end pipeline before we
		// wire real UE frames. Replace with producer-driven path next iteration.
		TestPatternFrame = 0;
		TWeakPtr<FNativeMacStreamer> WeakSelf = AsShared();
		TestPatternTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
			TEXT("NativeMacTestPattern"),
			1.0f / 30.0f,
			[WeakSelf](float DeltaTime) -> bool {
				if (auto Self = WeakSelf.Pin())
				{
					return Self->PushTestPatternFrame(DeltaTime);
				}
				return false;
			});

		FNativeMacSignallerConfig SigConfig;
		SigConfig.URL = ConnectionURL;
		SigConfig.StreamerId = StreamerId;
		Signaller = MakeShared<FNativeMacSignaller>(SigConfig);

		// Capture ICE servers from the config message so we can pass them to new peers.
		Signaller->OnConfig.BindLambda([this](TArray<FString> ServerURLs, FString /*raw*/) {
			IceServerURLs = MoveTemp(ServerURLs);
			UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Streamer] Received %d ICE servers from signaller"), IceServerURLs.Num());
		});

		// New browser player connected — create a peer connection for them.
		Signaller->OnPlayerConnected.BindLambda([this](FString PlayerId) {
			UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Streamer] Creating peer for player %s"), *PlayerId);
			TSharedPtr<FMacWebRTCPeer> Peer = MakeShared<FMacWebRTCPeer>(PlayerId, Signaller.ToSharedRef(), InputHandler);
			if (Peer->Initialize(IceServerURLs, VideoSource))
			{
				Peers.Add(PlayerId, Peer);
			}
			else
			{
				UE_LOG(LogPixelStreaming2NativeMac, Error, TEXT("[Streamer] Peer init failed for %s"), *PlayerId);
			}
		});

		// Browser sent us an SDP offer — route to the right peer.
		Signaller->OnPlayerOffer.BindLambda([this](FString PlayerId, FString Sdp) {
			if (TSharedPtr<FMacWebRTCPeer>* Peer = Peers.Find(PlayerId))
			{
				UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Streamer] Routing offer to peer %s (sdp len=%d)"), *PlayerId, Sdp.Len());
				(*Peer)->OnRemoteOffer(Sdp);
			}
			else
			{
				UE_LOG(LogPixelStreaming2NativeMac, Warning, TEXT("[Streamer] Got offer for unknown player %s — creating peer first"), *PlayerId);
				TSharedPtr<FMacWebRTCPeer> NewPeer = MakeShared<FMacWebRTCPeer>(PlayerId, Signaller.ToSharedRef(), InputHandler);
				if (NewPeer->Initialize(IceServerURLs, VideoSource))
				{
					Peers.Add(PlayerId, NewPeer);
					NewPeer->OnRemoteOffer(Sdp);
				}
			}
		});

		// Browser sent an ICE candidate — route to the peer.
		Signaller->OnIceCandidate.BindLambda([this](FString PlayerId, FString Sdp, int32 SdpMLineIndex, FString SdpMid) {
			if (TSharedPtr<FMacWebRTCPeer>* Peer = Peers.Find(PlayerId))
			{
				(*Peer)->OnRemoteIceCandidate(Sdp, SdpMLineIndex, SdpMid);
			}
		});

		Signaller->OnPlayerDisconnected.BindLambda([this](FString PlayerId) {
			UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Streamer] Dropping peer %s"), *PlayerId);
			Peers.Remove(PlayerId);
		});

		Signaller->Connect();
		bStreaming = true;
		bConnected = true;
		StreamingStartedEvent.Broadcast(this);
	}

	void FNativeMacStreamer::StopStreaming()
	{
		if (!bStreaming) return;
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("StopStreaming id=%s"), *StreamerId);
		if (TestPatternTickerHandle.IsValid())
		{
			FTSTicker::GetCoreTicker().RemoveTicker(TestPatternTickerHandle);
			TestPatternTickerHandle.Reset();
		}
		if (FrameCapturer.IsValid())
		{
			FrameCapturer->OnFrameCaptured.Remove(CaptureCompleteHandle);
			CaptureCompleteHandle.Reset();
			FrameCapturer.Reset();
		}
		Peers.Empty(); // dtors close PeerConnections
		VideoSource = nullptr;
		if (Signaller.IsValid())
		{
			Signaller->Disconnect();
			Signaller.Reset();
		}
		bStreaming = false;
		bConnected = false;
		StreamingStoppedEvent.Broadcast(this);
	}

	// Producer pushed a frame → FrameCapturer ran I420 conversion → here. Pull the
	// I420 buffer out of FrameCapturer and push to our libwebrtc track source.
	void FNativeMacStreamer::OnFrameCaptureComplete()
	{
		if (!FrameCapturer.IsValid() || !VideoSource) return;

		TSharedPtr<IPixelCaptureOutputFrame> OutputFrame =
			FrameCapturer->RequestFormat(PixelCaptureBufferFormat::FORMAT_I420);
		if (!OutputFrame.IsValid()) return;

		auto I420Out = StaticCastSharedPtr<FPixelCaptureOutputFrameI420>(OutputFrame);
		if (!I420Out.IsValid()) return;

		TSharedPtr<FPixelCaptureBufferI420> Buf = I420Out->GetI420Buffer();
		if (!Buf.IsValid()) return;

		const int W = Buf->GetWidth();
		const int H = Buf->GetHeight();
		if (W <= 0 || H <= 0) return;

		// Wrap PixelCapture's I420 buffer (zero-copy where possible) into a webrtc
		// I420Buffer by copying plane data. libwebrtc takes ownership.
		rtc::scoped_refptr<webrtc::I420Buffer> WebRTCBuf = webrtc::I420Buffer::Copy(
			W, H,
			Buf->GetDataY(), Buf->GetStrideY(),
			Buf->GetDataU(), Buf->GetStrideUV(),
			Buf->GetDataV(), Buf->GetStrideUV());

		VideoSource->PushI420(WebRTCBuf);
		LastRealFrameTimeSec = FPlatformTime::Seconds();

		static uint64 RealFrameCount = 0;
		++RealFrameCount;
		if (RealFrameCount == 1 || (RealFrameCount % 60) == 0)
		{
			UE_LOG(LogPixelStreaming2NativeMac, Log,
				TEXT("[RealProducer] Pushed I420 frame #%llu (%dx%d) to VideoSource"),
				RealFrameCount, W, H);
		}
	}

	// 30Hz test pattern: animated gradient that proves the encoder + RTP pipeline.
	// 640x480 I420 buffer; Y plane = horizontal gradient that scrolls, U/V planes pick
	// up a slowly-rotating hue. Skip pushing if no peer is sinking yet (saves CPU).
	bool FNativeMacStreamer::PushTestPatternFrame(float /*DeltaTime*/)
	{
		if (!VideoSource) return true; // keep ticker alive

		// Only fire the test pattern if no real producer frames have arrived recently
		// (within last 1 second). Otherwise we'd be racing real UE frames into the
		// track source. Real frames take precedence; test pattern is a fallback.
		const double Now = FPlatformTime::Seconds();
		if ((Now - LastRealFrameTimeSec) < 1.0)
		{
			return true;
		}

		constexpr int W = 640;
		constexpr int H = 480;
		rtc::scoped_refptr<webrtc::I420Buffer> Buffer = webrtc::I420Buffer::Create(W, H);

		const uint64 Phase = TestPatternFrame;
		uint8_t* Y = Buffer->MutableDataY();
		const int YStride = Buffer->StrideY();
		for (int y = 0; y < H; ++y)
		{
			uint8_t* Row = Y + y * YStride;
			for (int x = 0; x < W; ++x)
			{
				// Horizontal gradient scrolling at ~5px/frame, brightness modulated by row.
				const int v = (x + (int)Phase * 5) & 0xFF;
				Row[x] = static_cast<uint8_t>((v * (y + 1)) / H);
			}
		}
		uint8_t* U = Buffer->MutableDataU();
		uint8_t* V = Buffer->MutableDataV();
		const int UVStride = Buffer->StrideU();
		const uint8_t USample = 128 + static_cast<uint8_t>(64 * std::sin(Phase * 0.02f));
		const uint8_t VSample = 128 + static_cast<uint8_t>(64 * std::cos(Phase * 0.02f));
		for (int y = 0; y < H / 2; ++y)
		{
			std::memset(U + y * UVStride, USample, W / 2);
			std::memset(V + y * UVStride, VSample, W / 2);
		}

		VideoSource->PushI420(Buffer);
		++TestPatternFrame;

		if (TestPatternFrame == 1 || (TestPatternFrame % 60) == 0)
		{
			UE_LOG(LogPixelStreaming2NativeMac, Log,
				TEXT("[TestPattern] Pushed frame #%llu (%dx%d) to %d peer(s)"),
				TestPatternFrame, W, H, Peers.Num());
		}
		return true; // keep ticker alive
	}

	void FNativeMacStreamer::ForceKeyFrame()
	{
		UE_LOG(LogPixelStreaming2NativeMac, Verbose, TEXT("ForceKeyFrame on %d peers"), Peers.Num());
		for (auto& [PlayerId, Peer] : Peers)
		{
			Peer->ForceKeyFrame();
		}
	}

	void FNativeMacStreamer::FreezeStream(UTexture2D* Texture)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("FreezeStream (texture=%p)"), Texture);
	}

	void FNativeMacStreamer::UnfreezeStream()
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("UnfreezeStream"));
	}

	void FNativeMacStreamer::SendAllPlayersMessage(FString MessageType, const FString& Descriptor)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Verbose, TEXT("SendAllPlayersMessage type=%s"), *MessageType);
		// MILESTONE 3: serialize via DefaultDataProtocol, send on each player's DataChannel.
	}

	void FNativeMacStreamer::SendPlayerMessage(FString PlayerId, FString MessageType, const FString& Descriptor)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Verbose, TEXT("SendPlayerMessage player=%s type=%s"), *PlayerId, *MessageType);
	}

	void FNativeMacStreamer::SendFileData(const TArray64<uint8>& ByteData, FString& MimeType, FString& FileExtension)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Verbose, TEXT("SendFileData mime=%s ext=%s bytes=%lld"), *MimeType, *FileExtension, (int64)ByteData.Num());
	}

	void FNativeMacStreamer::KickPlayer(FString PlayerId)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("KickPlayer %s"), *PlayerId);
	}

	TArray<FString> FNativeMacStreamer::GetConnectedPlayers()
	{
		TArray<FString> Result;
		Result.Reserve(Peers.Num());
		for (const auto& [PlayerId, Peer] : Peers)
		{
			if (Peer.IsValid() && Peer->IsConnected())
			{
				Result.Add(PlayerId);
			}
		}
		return Result;
	}

	TWeakPtr<IPixelStreaming2AudioSink> FNativeMacStreamer::GetPeerAudioSink(FString PlayerId) { return nullptr; }
	TWeakPtr<IPixelStreaming2AudioSink> FNativeMacStreamer::GetUnlistenedAudioSink()			{ return nullptr; }
	TWeakPtr<IPixelStreaming2VideoSink> FNativeMacStreamer::GetPeerVideoSink(FString PlayerId) { return nullptr; }
	TWeakPtr<IPixelStreaming2VideoSink> FNativeMacStreamer::GetUnwatchedVideoSink()			{ return nullptr; }

	void FNativeMacStreamer::SetConfigOption(const FName& OptionName, const FString& Value)
	{
		if (Value.IsEmpty())
		{
			ConfigOptions.Remove(OptionName);
		}
		else
		{
			ConfigOptions.Add(OptionName, Value);
		}
	}

	bool FNativeMacStreamer::GetConfigOption(const FName& OptionName, FString& OutValue)
	{
		if (const FString* Found = ConfigOptions.Find(OptionName))
		{
			OutValue = *Found;
			return true;
		}
		return false;
	}

	void FNativeMacStreamer::PlayerRequestsBitrate(FString PlayerId, int MinBitrate, int MaxBitrate)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Verbose, TEXT("PlayerRequestsBitrate player=%s min=%d max=%d"), *PlayerId, MinBitrate, MaxBitrate);
	}

	void FNativeMacStreamer::RefreshStreamBitrate()
	{
		UE_LOG(LogPixelStreaming2NativeMac, Verbose, TEXT("RefreshStreamBitrate"));
	}
} // namespace UE::PixelStreaming2NativeMac
