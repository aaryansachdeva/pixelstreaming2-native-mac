// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#pragma once

#include "CoreMinimal.h"
#include "IPixelStreaming2Streamer.h"
#include "IPixelStreaming2InputHandler.h"
#include "Containers/Ticker.h"

THIRD_PARTY_INCLUDES_START
#include "api/scoped_refptr.h"
THIRD_PARTY_INCLUDES_END

namespace UE::PixelStreaming2
{
	class FVideoCapturer;
}

namespace UE::PixelStreaming2NativeMac
{
	class FNativeMacSignaller;
	class FMacWebRTCPeer;
	class FMacVideoTrackSource;

	// IPixelStreaming2Streamer implementation. Owns the per-streamer libwebrtc
	// video track source + per-player FMacWebRTCPeer instances, drives the
	// signaller, and bridges Epic's PixelCapture I420 conversion into our
	// libwebrtc track source.
	//
	// Not yet implemented: audio (UE Submix → libwebrtc AudioTrackSource).
	class FNativeMacStreamer
		: public IPixelStreaming2Streamer
		, public TSharedFromThis<FNativeMacStreamer>
	{
	public:
		FNativeMacStreamer(const FString& InStreamerId);
		virtual ~FNativeMacStreamer();

		// IPixelStreaming2Streamer — lifecycle
		virtual void  Initialize() override;
		virtual void  SetStreamFPS(int32 InFramesPerSecond) override;
		virtual int32 GetStreamFPS() override;
		virtual void  SetCoupleFramerate(bool bCouple) override;

		// IPixelStreaming2Streamer — video/audio producers
		virtual void									SetVideoProducer(TSharedPtr<IPixelStreaming2VideoProducer> Input) override;
		virtual TWeakPtr<IPixelStreaming2VideoProducer> GetVideoProducer() override;
		virtual void									AddAudioProducer(TSharedPtr<IPixelStreaming2AudioProducer> AudioProducer) override;
		virtual void									RemoveAudioProducer(TSharedPtr<IPixelStreaming2AudioProducer> AudioProducer) override;
		virtual TArray<TWeakPtr<IPixelStreaming2AudioProducer>> GetAudioProducers() override;

		// IPixelStreaming2Streamer — connection
		virtual void	SetConnectionURL(const FString& InConnectionURL) override;
		virtual FString GetConnectionURL() override;
		virtual FString GetId() override { return StreamerId; }
		virtual bool	IsConnected() override { return bConnected; }
		virtual void	StartStreaming() override;
		virtual void	StopStreaming() override;
		virtual bool	IsStreaming() const override { return bStreaming; }

		// IPixelStreaming2Streamer — events
		virtual FPreConnectionEvent&	OnPreConnection() override { return PreConnectionEvent; }
		virtual FStreamingStartedEvent& OnStreamingStarted() override { return StreamingStartedEvent; }
		virtual FStreamingStoppedEvent& OnStreamingStopped() override { return StreamingStoppedEvent; }

		// IPixelStreaming2Streamer — frame control
		virtual void ForceKeyFrame() override;
		virtual void FreezeStream(UTexture2D* Texture) override;
		virtual void UnfreezeStream() override;

		// IPixelStreaming2Streamer — messaging
		virtual void			SendAllPlayersMessage(FString MessageType, const FString& Descriptor) override;
		virtual void			SendPlayerMessage(FString PlayerId, FString MessageType, const FString& Descriptor) override;
		virtual void			SendFileData(const TArray64<uint8>& ByteData, FString& MimeType, FString& FileExtension) override;
		virtual void			KickPlayer(FString PlayerId) override;
		virtual TArray<FString> GetConnectedPlayers() override;

		// IPixelStreaming2Streamer — handler/sink accessors
		virtual TWeakPtr<IPixelStreaming2InputHandler> GetInputHandler() override { return InputHandler; }
		virtual TWeakPtr<IPixelStreaming2AudioSink>	   GetPeerAudioSink(FString PlayerId) override;
		virtual TWeakPtr<IPixelStreaming2AudioSink>	   GetUnlistenedAudioSink() override;
		virtual TWeakPtr<IPixelStreaming2VideoSink>	   GetPeerVideoSink(FString PlayerId) override;
		virtual TWeakPtr<IPixelStreaming2VideoSink>	   GetUnwatchedVideoSink() override;

		// IPixelStreaming2Streamer — config + bitrate
		virtual void SetConfigOption(const FName& OptionName, const FString& Value) override;
		virtual bool GetConfigOption(const FName& OptionName, FString& OutValue) override;
		virtual void PlayerRequestsBitrate(FString PlayerId, int MinBitrate, int MaxBitrate) override;
		virtual void RefreshStreamBitrate() override;

	private:
		FString StreamerId;
		FString ConnectionURL;
		int32   StreamFPS = 60;
		bool    bCoupleFramerate = false;
		bool    bConnected = false;
		bool    bStreaming = false;

		TSharedPtr<IPixelStreaming2InputHandler>		InputHandler;
		TSharedPtr<IPixelStreaming2VideoProducer>		VideoProducer;
		TArray<TSharedPtr<IPixelStreaming2AudioProducer>> AudioProducers;
		TMap<FName, FString>							ConfigOptions;
		TSharedPtr<FNativeMacSignaller>					Signaller;
		TArray<FString>									IceServerURLs;
		TMap<FString, TSharedPtr<FMacWebRTCPeer>>		Peers;

		// One video source per streamer, fanned out to all peer transceivers via
		// libwebrtc's broadcaster. Created in StartStreaming; lives for the lifetime
		// of the streaming session.
		rtc::scoped_refptr<FMacVideoTrackSource>		VideoSource;

		// PixelCapture pipeline: producer pushes RHI frames → FrameCapturer runs them
		// through I420 conversion → on completion, OnCaptureComplete pulls the I420
		// buffer and pushes to VideoSource. Owned for the lifetime of the streamer.
		TSharedPtr<UE::PixelStreaming2::FVideoCapturer>	FrameCapturer;
		FDelegateHandle									CaptureCompleteHandle;
		double											LastRealFrameTimeSec = 0.0;

		// Test pattern: 30Hz ticker pushes synthetic I420 frames to VideoSource.
		// Only fires when no real producer frames have arrived recently.
		FTSTicker::FDelegateHandle						TestPatternTickerHandle;
		uint64											TestPatternFrame = 0;

		bool PushTestPatternFrame(float DeltaTime);
		void OnFrameCaptureComplete();
		void PushI420OutputFrameToTrackSource();

		FPreConnectionEvent		PreConnectionEvent;
		FStreamingStartedEvent	StreamingStartedEvent;
		FStreamingStoppedEvent	StreamingStoppedEvent;
	};
} // namespace UE::PixelStreaming2NativeMac
