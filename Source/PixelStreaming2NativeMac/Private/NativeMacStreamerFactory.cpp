// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#include "NativeMacStreamerFactory.h"

#include "Engine/GameEngine.h"
#include "Engine/GameViewportClient.h"
#include "IPixelStreaming2InputHandler.h"
#include "MacBackBufferProducer.h"
#include "NativeMacLogging.h"
#include "NativeMacStreamer.h"
#include "Widgets/SWindow.h"

namespace UE::PixelStreaming2NativeMac
{
	FNativeMacStreamerFactory::FNativeMacStreamerFactory()
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("FNativeMacStreamerFactory constructed — auto-registering with PS2 modular features"));
	}

	FString FNativeMacStreamerFactory::GetStreamType()
	{
		return NATIVE_MAC_STREAM_TYPE;
	}

	TSharedPtr<IPixelStreaming2Streamer> FNativeMacStreamerFactory::CreateNewStreamer(const FString& StreamerId)
	{
		UE_LOG(LogPixelStreaming2NativeMac, Log, TEXT("FNativeMacStreamerFactory::CreateNewStreamer id=%s"), *StreamerId);

		TSharedPtr<IPixelStreaming2Streamer> NewStreamer = MakeShared<FNativeMacStreamer>(StreamerId);

		// Mirror RTCStreamerFactory: bind the game viewport's window to the input handler
		// so input events route to the right window.
		if (UGameEngine* GameEngine = Cast<UGameEngine>(GEngine))
		{
			if (GameEngine->GameViewport)
			{
				TSharedPtr<SWindow> TargetWindow = GameEngine->GameViewport->GetWindow();
				TSharedPtr<IPixelStreaming2InputHandler> InputHandler = NewStreamer->GetInputHandler().Pin();
				if (TargetWindow.IsValid() && InputHandler.IsValid())
				{
					InputHandler->SetTargetWindow(TargetWindow);
				}
				else
				{
					UE_LOG(LogPixelStreaming2NativeMac, Warning, TEXT("CreateNewStreamer: target window or input handler not valid"));
				}
			}
		}

		// Attach our Mac-safe backbuffer producer. Mirrors what Epic's FRTCStreamerFactory
		// does with FVideoProducerBackBuffer::Create(), but ours hardware-blits the
		// backbuffer to a sampleable intermediate first (bypasses the M3/M4 SRV crash).
		NewStreamer->SetVideoProducer(FMacBackBufferProducer::Create());

		return NewStreamer;
	}
} // namespace UE::PixelStreaming2NativeMac
