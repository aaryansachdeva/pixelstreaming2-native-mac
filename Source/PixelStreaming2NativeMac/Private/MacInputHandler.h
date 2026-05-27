// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs
//
// MacInputHandler — a properly-initialized FPixelStreaming2InputHandler subclass.
//
// Why it exists: IPixelStreaming2InputModule::Get().CreateInputHandler() returns a
// vanilla FPixelStreaming2InputHandler with NO data protocols set (the FRTCInputHandler
// in PS2RTC sets them explicitly in its constructor; the public CreateInputHandler
// doesn't do the equivalent). Calling RegisterMessageHandler on a vanilla handler trips
// an assertion at SharedPointer.h:1112 because the ToStreamerProtocol member is null.
//
// We can't depend on PixelStreaming2RTC to get FRTCInputHandler because PS2RTC pulls in
// the closed EpicRtc binary which defeats our entire libwebrtc architecture. So we
// replicate FRTCInputHandler's setup here: subclass FPixelStreaming2InputHandler, set
// both protocols in the constructor, register the same message handlers Epic does.
//
// Scope: mouse, keyboard, touch, UIInteraction, Command, TextboxEntry. Gamepad and XR
// intentionally omitted — they're skipped to reduce the surface for upstream Epic-bug
// regressions; bolt them on if you need them.
//
// Threading: OnMessage(SourceId, Buffer) is called from MacWebRTCPeer's DataChannel
// observer thread. We marshal to the game thread before dispatching to Slate.

#pragma once

#include "CoreMinimal.h"
#include "InputHandler.h"  // Internal/ of PixelStreaming2Input — base class
#include "Serialization/MemoryReader.h"

namespace UE::PixelStreaming2NativeMac
{
	class FMacInputHandler : public UE::PixelStreaming2Input::FPixelStreaming2InputHandler
	{
	public:
		static TSharedPtr<FMacInputHandler> Create();

		FMacInputHandler();
		virtual ~FMacInputHandler();

	protected:
		// Mouse — the primary input class for typical pixel-streaming viewers.
		void HandleOnMouseEnter(FMemoryReader Ar);
		void HandleOnMouseLeave(FMemoryReader Ar);
		void HandleOnMouseDown(FMemoryReader Ar);
		void HandleOnMouseUp(FMemoryReader Ar);
		void HandleOnMouseMove(FMemoryReader Ar);
		void HandleOnMouseWheel(FMemoryReader Ar);
		void HandleOnMouseDoubleClick(FMemoryReader Ar);

		// Keyboard — secondary, but useful for debug shortcuts + textbox entry support.
		void HandleOnKeyChar(FMemoryReader Ar);
		void HandleOnKeyDown(FMemoryReader Ar);
		void HandleOnKeyUp(FMemoryReader Ar);

		// Touch — for iPad/iPhone viewers if we ever go there. Cheap to include.
		void HandleOnTouchStarted(FMemoryReader Ar);
		void HandleOnTouchMoved(FMemoryReader Ar);
		void HandleOnTouchEnded(FMemoryReader Ar);

		// App-level commands and UIInteraction descriptors.
		void HandleUIInteraction(FMemoryReader Ar);
		void HandleOnCommand(FString SourceId, FMemoryReader Ar);
		void HandleOnTextboxEntry(FMemoryReader Ar);

	private:
		// Diagnostic counters — atomic since OnMessage can be invoked from libwebrtc's
		// signaling thread (and we want to read them from the game thread).
		std::atomic<uint64_t> MessageCount{ 0 };
		std::atomic<uint64_t> MalformedMessageCount{ 0 };
		std::atomic<uint64_t> UnknownHandlerCount{ 0 };
	};
} // namespace UE::PixelStreaming2NativeMac
