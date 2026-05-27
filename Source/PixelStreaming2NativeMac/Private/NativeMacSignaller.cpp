// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#include "NativeMacSignaller.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "NativeMacLogging.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "TimerManager.h"
#include "WebSocketsModule.h"

namespace UE::PixelStreaming2NativeMac
{
	static constexpr double MAX_RECONNECT_DELAY_SECONDS = 5.0;

	FNativeMacSignaller::FNativeMacSignaller(const FNativeMacSignallerConfig& InConfig)
		: Config(InConfig)
	{
	}

	FNativeMacSignaller::~FNativeMacSignaller()
	{
		Disconnect();
	}

	void FNativeMacSignaller::Connect()
	{
		Disconnect();

		if (!FModuleManager::Get().IsModuleLoaded("WebSockets"))
		{
			FModuleManager::Get().LoadModule("WebSockets");
		}

		Log(FString::Printf(TEXT("Connecting to %s as streamer '%s' (protocol %s)"),
			*Config.URL, *Config.StreamerId, *Config.ProtocolVersion));

		// PS protocol is plain ws://, no subprotocol negotiation.
		Socket = FWebSocketsModule::Get().CreateWebSocket(Config.URL, TEXT(""));

		Socket->OnConnected().AddSP(SharedThis(this), &FNativeMacSignaller::HandleOnConnected);
		Socket->OnConnectionError().AddSP(SharedThis(this), &FNativeMacSignaller::HandleOnConnectionError);
		Socket->OnClosed().AddSP(SharedThis(this), &FNativeMacSignaller::HandleOnClosed);
		Socket->OnMessage().AddSP(SharedThis(this), &FNativeMacSignaller::HandleOnMessage);

		Socket->Connect();
	}

	void FNativeMacSignaller::Disconnect()
	{
		if (Socket.IsValid())
		{
			Socket->OnConnected().RemoveAll(this);
			Socket->OnConnectionError().RemoveAll(this);
			Socket->OnClosed().RemoveAll(this);
			Socket->OnMessage().RemoveAll(this);
			if (Socket->IsConnected())
			{
				Socket->Close();
			}
			Socket.Reset();
		}
		bRegistered = false;

		if (GEngine && GEngine->GetWorld())
		{
			GEngine->GetWorld()->GetTimerManager().ClearTimer(ReconnectTimer);
		}
	}

	bool FNativeMacSignaller::IsConnected() const
	{
		return Socket.IsValid() && Socket->IsConnected();
	}

	// Incoming -------------------------------------------------------------

	void FNativeMacSignaller::HandleOnConnected()
	{
		Log(TEXT("WebSocket connected — waiting for config/identify"));
		ReconnectDelaySeconds = 0.5;
		// Don't send endpointId yet — wait for the server's config or identify message
		// so we know which protocol version it speaks. Mirrors Swift impl.
	}

	void FNativeMacSignaller::HandleOnConnectionError(const FString& Error)
	{
		Log(FString::Printf(TEXT("WebSocket connection error: %s"), *Error));
		ScheduleReconnect();
	}

	void FNativeMacSignaller::HandleOnClosed(int32 StatusCode, const FString& Reason, bool bWasClean)
	{
		Log(FString::Printf(TEXT("WebSocket closed code=%d reason='%s' clean=%s"),
			StatusCode, *Reason, bWasClean ? TEXT("yes") : TEXT("no")));
		bRegistered = false;
		ScheduleReconnect();
	}

	void FNativeMacSignaller::HandleOnMessage(const FString& Message)
	{
		TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Message);
		TSharedPtr<FJsonObject>   Obj;
		if (!FJsonSerializer::Deserialize(Reader, Obj) || !Obj.IsValid())
		{
			Log(FString::Printf(TEXT("Received non-JSON: %s"), *Message.Left(120)));
			return;
		}

		FString Type;
		if (!Obj->TryGetStringField(TEXT("type"), Type))
		{
			Log(TEXT("Received JSON without 'type' field"));
			return;
		}

		if (Type == TEXT("config"))
		{
			TArray<FString> IceURLs;
			const TSharedPtr<FJsonObject>* PCO;
			if (Obj->TryGetObjectField(TEXT("peerConnectionOptions"), PCO))
			{
				const TArray<TSharedPtr<FJsonValue>>* IceServers;
				if ((*PCO)->TryGetArrayField(TEXT("iceServers"), IceServers))
				{
					for (const TSharedPtr<FJsonValue>& Server : *IceServers)
					{
						const TSharedPtr<FJsonObject>* ServerObj;
						if (Server->TryGetObject(ServerObj))
						{
							const TArray<TSharedPtr<FJsonValue>>* URLs;
							if ((*ServerObj)->TryGetArrayField(TEXT("urls"), URLs))
							{
								for (const TSharedPtr<FJsonValue>& URLVal : *URLs)
								{
									IceURLs.Add(URLVal->AsString());
								}
							}
						}
					}
				}
			}
			OnConfig.ExecuteIfBound(IceURLs, Message);
			RegisterEndpointOnce();
		}
		else if (Type == TEXT("identify"))
		{
			// Older Wilbur sends identify instead of config-first.
			RegisterEndpointOnce();
		}
		else if (Type == TEXT("playerConnected"))
		{
			FString PlayerId;
			if (Obj->TryGetStringField(TEXT("playerId"), PlayerId))
			{
				Log(FString::Printf(TEXT("playerConnected %s"), *PlayerId));
				OnPlayerConnected.ExecuteIfBound(PlayerId);
			}
		}
		else if (Type == TEXT("playerDisconnected"))
		{
			FString PlayerId;
			if (Obj->TryGetStringField(TEXT("playerId"), PlayerId))
			{
				Log(FString::Printf(TEXT("playerDisconnected %s"), *PlayerId));
				OnPlayerDisconnected.ExecuteIfBound(PlayerId);
			}
		}
		else if (Type == TEXT("offer"))
		{
			FString PlayerId, Sdp;
			if (Obj->TryGetStringField(TEXT("playerId"), PlayerId) && Obj->TryGetStringField(TEXT("sdp"), Sdp))
			{
				OnPlayerOffer.ExecuteIfBound(PlayerId, Sdp);
			}
		}
		else if (Type == TEXT("answer"))
		{
			FString PlayerId, Sdp;
			if (Obj->TryGetStringField(TEXT("playerId"), PlayerId) && Obj->TryGetStringField(TEXT("sdp"), Sdp))
			{
				OnPlayerAnswer.ExecuteIfBound(PlayerId, Sdp);
			}
		}
		else if (Type == TEXT("iceCandidate"))
		{
			FString PlayerId;
			Obj->TryGetStringField(TEXT("playerId"), PlayerId);

			const TSharedPtr<FJsonObject>* Cand;
			if (Obj->TryGetObjectField(TEXT("candidate"), Cand))
			{
				FString Sdp, SdpMid;
				int32 SdpMLineIndex = 0;
				(*Cand)->TryGetStringField(TEXT("candidate"), Sdp);
				(*Cand)->TryGetStringField(TEXT("sdpMid"), SdpMid);
				(*Cand)->TryGetNumberField(TEXT("sdpMLineIndex"), SdpMLineIndex);
				OnIceCandidate.ExecuteIfBound(PlayerId, Sdp, SdpMLineIndex, SdpMid);
			}
		}
		else if (Type == TEXT("ping"))
		{
			TSharedRef<FJsonObject> Pong = MakeShared<FJsonObject>();
			Pong->SetStringField(TEXT("type"), TEXT("pong"));
			Pong->SetNumberField(TEXT("time"), FDateTime::UtcNow().ToUnixTimestamp() * 1000);
			SendJson(Pong);
		}
		else if (Type == TEXT("endpointIdConfirm"))
		{
			FString CommittedId;
			Obj->TryGetStringField(TEXT("committedId"), CommittedId);
			Log(FString::Printf(TEXT("Streamer registered as '%s'"), *CommittedId));
		}
		else
		{
			Log(FString::Printf(TEXT("Unknown message type: %s"), *Type));
		}
	}

	// Outgoing -------------------------------------------------------------

	void FNativeMacSignaller::RegisterEndpointOnce()
	{
		if (bRegistered) return;
		bRegistered = true;

		TSharedRef<FJsonObject> Payload = MakeShared<FJsonObject>();
		Payload->SetStringField(TEXT("type"), TEXT("endpointId"));
		Payload->SetStringField(TEXT("id"), Config.StreamerId);
		Payload->SetStringField(TEXT("protocolVersion"), Config.ProtocolVersion);
		SendJson(Payload);
		Log(FString::Printf(TEXT("Sent endpointId as '%s'"), *Config.StreamerId));
	}

	void FNativeMacSignaller::SendAnswer(const FString& PlayerId, const FString& Sdp)
	{
		TSharedRef<FJsonObject> Payload = MakeShared<FJsonObject>();
		Payload->SetStringField(TEXT("type"), TEXT("answer"));
		Payload->SetStringField(TEXT("sdp"), Sdp);
		Payload->SetStringField(TEXT("playerId"), PlayerId);
		SendJson(Payload);
	}

	void FNativeMacSignaller::SendOffer(const FString& PlayerId, const FString& Sdp)
	{
		TSharedRef<FJsonObject> Payload = MakeShared<FJsonObject>();
		Payload->SetStringField(TEXT("type"), TEXT("offer"));
		Payload->SetStringField(TEXT("sdp"), Sdp);
		Payload->SetStringField(TEXT("playerId"), PlayerId);
		SendJson(Payload);
	}

	void FNativeMacSignaller::SendIceCandidate(const FString& PlayerId, const FString& Sdp, int32 SdpMLineIndex, const FString& SdpMid)
	{
		TSharedRef<FJsonObject> Candidate = MakeShared<FJsonObject>();
		Candidate->SetStringField(TEXT("candidate"), Sdp);
		Candidate->SetNumberField(TEXT("sdpMLineIndex"), SdpMLineIndex);
		Candidate->SetStringField(TEXT("sdpMid"), SdpMid);

		TSharedRef<FJsonObject> Payload = MakeShared<FJsonObject>();
		Payload->SetStringField(TEXT("type"), TEXT("iceCandidate"));
		Payload->SetObjectField(TEXT("candidate"), Candidate);
		Payload->SetStringField(TEXT("playerId"), PlayerId);
		SendJson(Payload);
	}

	void FNativeMacSignaller::SendJson(const TSharedRef<FJsonObject>& Payload)
	{
		if (!Socket.IsValid() || !Socket->IsConnected())
		{
			Log(TEXT("SendJson called but socket not connected — dropping"));
			return;
		}
		FString Serialized;
		TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Serialized);
		FJsonSerializer::Serialize(Payload, Writer);
		Socket->Send(Serialized);
	}

	void FNativeMacSignaller::ScheduleReconnect()
	{
		const double Delay = ReconnectDelaySeconds;
		ReconnectDelaySeconds = FMath::Min(MAX_RECONNECT_DELAY_SECONDS, ReconnectDelaySeconds * 2);

		Log(FString::Printf(TEXT("Reconnecting in %.1fs"), Delay));

		if (GEngine && GEngine->GetWorld())
		{
			TWeakPtr<FNativeMacSignaller> WeakSelf = SharedThis(this);
			GEngine->GetWorld()->GetTimerManager().SetTimer(
				ReconnectTimer,
				FTimerDelegate::CreateLambda([WeakSelf]()
				{
					if (TSharedPtr<FNativeMacSignaller> Self = WeakSelf.Pin())
					{
						Self->Connect();
					}
				}),
				Delay,
				false);
		}
	}

	void FNativeMacSignaller::Log(const FString& Msg) const
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("[Signaller] %s"), *Msg);
		OnLog.ExecuteIfBound(Msg);
	}
} // namespace UE::PixelStreaming2NativeMac
