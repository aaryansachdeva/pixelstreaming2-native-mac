// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#pragma once

#include "CoreMinimal.h"
#include "IWebSocket.h"
#include "Templates/SharedPointer.h"

namespace UE::PixelStreaming2NativeMac
{
	// Connects to a Pixel-Streaming-protocol-compatible signalling server (Wilbur or
	// Epic's lib-pixelstreamingsignalling-ue5.x) as a STREAMER.
	//
	// Protocol reference: SIGNALLING_VERSION = "1.3.0"
	//   - Connect to ws://host:port (default 8888 streamer endpoint)
	//   - Send:    { type: "endpointId", id: "...", protocolVersion: "1.3.0" }
	//   - Receive: { type: "config", peerConnectionOptions: { iceServers: [...] } }
	//   - Receive: { type: "playerConnected", playerId, dataChannel, sfu }
	//   - Receive: { type: "offer", sdp, playerId }   ← browser is the offerer
	//   - Send:    { type: "answer", sdp, playerId }
	//   - Send/Receive: { type: "iceCandidate", candidate, playerId }
	//
	// This class is independent of libwebrtc — Milestone 1 only proves we can talk
	// to Wilbur. Milestone 2 wires SDP/ICE messages into a real PeerConnection.
	//
	// Direct port of a Swift prototype's WilburStreamerClient to UE's IWebSocket.

	struct FNativeMacSignallerConfig
	{
		FString URL;                  // ws://host:port
		FString StreamerId = TEXT("DefaultStreamer");
		FString ProtocolVersion = TEXT("1.3.0");
	};

	DECLARE_DELEGATE_TwoParams(FOnSignallerConfig, TArray<FString> /*iceServerURLs*/, FString /*rawConfigJson*/);
	DECLARE_DELEGATE_OneParam(FOnSignallerPlayerConnected, FString /*playerId*/);
	DECLARE_DELEGATE_OneParam(FOnSignallerPlayerDisconnected, FString /*playerId*/);
	DECLARE_DELEGATE_TwoParams(FOnSignallerPlayerOffer, FString /*playerId*/, FString /*sdp*/);
	DECLARE_DELEGATE_TwoParams(FOnSignallerPlayerAnswer, FString /*playerId*/, FString /*sdp*/);
	DECLARE_DELEGATE_FourParams(FOnSignallerIceCandidate, FString /*playerId*/, FString /*sdp*/, int32 /*sdpMLineIndex*/, FString /*sdpMid*/);
	DECLARE_DELEGATE_OneParam(FOnSignallerLog, FString /*message*/);

	class FNativeMacSignaller : public TSharedFromThis<FNativeMacSignaller>
	{
	public:
		FNativeMacSignaller(const FNativeMacSignallerConfig& InConfig);
		~FNativeMacSignaller();

		void Connect();
		void Disconnect();
		bool IsConnected() const;

		// Outgoing — to be called by the streamer when its PeerConnection produces SDP/ICE.
		void SendAnswer(const FString& PlayerId, const FString& Sdp);
		void SendOffer(const FString& PlayerId, const FString& Sdp);
		void SendIceCandidate(const FString& PlayerId, const FString& Sdp, int32 SdpMLineIndex, const FString& SdpMid);

		// Delegates — bind from the streamer.
		FOnSignallerConfig             OnConfig;
		FOnSignallerPlayerConnected    OnPlayerConnected;
		FOnSignallerPlayerDisconnected OnPlayerDisconnected;
		FOnSignallerPlayerOffer        OnPlayerOffer;
		FOnSignallerPlayerAnswer       OnPlayerAnswer;
		FOnSignallerIceCandidate       OnIceCandidate;
		FOnSignallerLog                OnLog;

	private:
		void HandleOnConnected();
		void HandleOnConnectionError(const FString& Error);
		void HandleOnClosed(int32 StatusCode, const FString& Reason, bool bWasClean);
		void HandleOnMessage(const FString& Message);

		void RegisterEndpointOnce();
		void SendJson(const TSharedRef<class FJsonObject>& Payload);
		void ScheduleReconnect();
		void Log(const FString& Msg) const;

		FNativeMacSignallerConfig Config;
		TSharedPtr<IWebSocket>    Socket;

		bool   bRegistered = false;
		double ReconnectDelaySeconds = 0.5;
		FTimerHandle ReconnectTimer;
	};
} // namespace UE::PixelStreaming2NativeMac
