// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs

#include "MacInputHandler.h"
#include "NativeMacLogging.h"

#include "DefaultDataProtocol.h"   // Internal/ of PS2Input — GetDefault*Protocol
#include "InputStructures.h"        // Internal/ of PS2Input — TPayload
#include "JavaScriptKeyCodes.inl"   // Internal/ of PS2Input — JavaScriptKeyCodeToFKey

#include "Engine/Engine.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Application/SlateUser.h"
#include "InputCoreTypes.h"
#include "PixelStreaming2Common.h"  // Internal/ of PixelStreaming2 — InputComponents map
#include "PixelStreaming2PluginSettings.h" // Internal/ of PixelStreaming2Settings — CVarInputAllowConsoleCommands
#include "PixelStreaming2Utils.h"
#include "Blueprints/PixelStreaming2InputComponent.h"
#include "Widgets/Input/SEditableText.h"
#include "Widgets/Text/SMultiLineEditableText.h"

namespace UE::PixelStreaming2NativeMac
{
	using namespace UE::PixelStreaming2Input;

	// ---- Safe-parse helpers --------------------------------------------------
	//
	// FArchive sets bArIsError if a read goes past the buffer's end. We check that
	// after each parse and bail with a counter increment + rate-limited warning.
	// Prevents a malformed browser-side message from corrupting our state or
	// crashing the handler.

	namespace
	{
		// Returns true if Ar is still in a clean state after the caller's read.
		// On error, logs (rate-limited) and returns false. Caller should early-return.
		bool CheckArchive(FMemoryReader& Ar, const TCHAR* MessageName, std::atomic<uint64_t>& Counter)
		{
			if (Ar.IsError())
			{
				const uint64_t N = Counter.fetch_add(1, std::memory_order_relaxed) + 1;
				if (N <= 5 || (N % 60) == 0)
				{
					UE_LOG(LogPixelStreaming2NativeMac, Warning,
						TEXT("[Input] Malformed %s message (parse went past buffer end). total_malformed=%llu"),
						MessageName, N);
				}
				return false;
			}
			return true;
		}
	}

	// ---- Lifecycle -----------------------------------------------------------

	TSharedPtr<FMacInputHandler> FMacInputHandler::Create()
	{
		return MakeShareable<FMacInputHandler>(new FMacInputHandler());
	}

	FMacInputHandler::FMacInputHandler()
	{
		// The original bug: vanilla FPixelStreaming2InputHandler is created with these
		// member pointers null, and RegisterMessageHandler dereferences ToStreamerProtocol.
		// FRTCInputHandler in PS2RTC sets these explicitly. We replicate the fix here.
		ToStreamerProtocol = UE::PixelStreaming2Input::GetDefaultToStreamerProtocol();
		FromStreamerProtocol = UE::PixelStreaming2Input::GetDefaultFromStreamerProtocol();

		// Defense in depth: sanity-check the protocols got set. If GetDefault*Protocol
		// changes API in a future PS2 version this fires early instead of silently
		// regressing to the original "RegisterMessageHandler crashes" bug.
		if (!ToStreamerProtocol.IsValid() || !FromStreamerProtocol.IsValid())
		{
			UE_LOG(LogPixelStreaming2NativeMac, Error,
				TEXT("[InputHandler] CRITICAL: GetDefault*Protocol returned null — handler will not dispatch any messages"));
			return; // Can't register handlers without a protocol — leave dispatch table empty.
		}

		UE_LOG(LogPixelStreaming2NativeMac, Log,
			TEXT("[InputHandler] FMacInputHandler ctor — protocols set, registering message handlers"));

		// Mouse — primary input class.
		RegisterMessageHandler("MouseEnter", [this](FString SourceId, FMemoryReader Ar) { HandleOnMouseEnter(Ar); });
		RegisterMessageHandler("MouseLeave", [this](FString SourceId, FMemoryReader Ar) { HandleOnMouseLeave(Ar); });
		RegisterMessageHandler("MouseUp",    [this](FString SourceId, FMemoryReader Ar) { HandleOnMouseUp(Ar); });
		RegisterMessageHandler("MouseDown",  [this](FString SourceId, FMemoryReader Ar) { HandleOnMouseDown(Ar); });
		RegisterMessageHandler("MouseMove",  [this](FString SourceId, FMemoryReader Ar) { HandleOnMouseMove(Ar); });
		RegisterMessageHandler("MouseWheel", [this](FString SourceId, FMemoryReader Ar) { HandleOnMouseWheel(Ar); });
		RegisterMessageHandler("MouseDouble",[this](FString SourceId, FMemoryReader Ar) { HandleOnMouseDoubleClick(Ar); });

		// Keyboard — secondary but cheap to include.
		RegisterMessageHandler("KeyPress", [this](FString SourceId, FMemoryReader Ar) { HandleOnKeyChar(Ar); });
		RegisterMessageHandler("KeyUp",    [this](FString SourceId, FMemoryReader Ar) { HandleOnKeyUp(Ar); });
		RegisterMessageHandler("KeyDown",  [this](FString SourceId, FMemoryReader Ar) { HandleOnKeyDown(Ar); });

		// Touch — useful for iPad / iPhone viewers.
		RegisterMessageHandler("TouchStart", [this](FString SourceId, FMemoryReader Ar) { HandleOnTouchStarted(Ar); });
		RegisterMessageHandler("TouchMove",  [this](FString SourceId, FMemoryReader Ar) { HandleOnTouchMoved(Ar); });
		RegisterMessageHandler("TouchEnd",   [this](FString SourceId, FMemoryReader Ar) { HandleOnTouchEnded(Ar); });

		// App-level. UIInteraction is the catch-all for app-defined messages.
		RegisterMessageHandler("UIInteraction", [this](FString SourceId, FMemoryReader Ar) { HandleUIInteraction(Ar); });
		RegisterMessageHandler("Command",       [this](FString SourceId, FMemoryReader Ar) { HandleOnCommand(SourceId, Ar); });
		RegisterMessageHandler("TextboxEntry",  [this](FString SourceId, FMemoryReader Ar) { HandleOnTextboxEntry(Ar); });

		// Older PS frontend versions emit RequestQualityControl — no-op handler so we
		// don't get "no handler registered" warnings every time.
		RegisterMessageHandler("RequestQualityControl", [](FString SourceId, FMemoryReader Ar) { /* no-op */ });

		// ---- Command sub-handlers ------------------------------------------------
		//
		// HandleOnCommand (below) walks the CommandHandlers map looking for a key
		// matching one in the descriptor JSON. Vanilla PS2's RTC subclass
		// (FRTCInputHandler) populates these in its ctor; we subclass the base
		// FPixelStreaming2InputHandler directly so CommandHandlers stays empty
		// until WE populate it here. Without these, the SDK's `MatchViewportRes`
		// resize messages and any `ConsoleCommand` pokes from the browser are
		// received by HandleOnCommand and dropped silently — the symptom is "the
		// backbuffer never resizes despite the browser firing Resolution.Width".
		// Copies the FRTCInputHandler pattern (RTCInputHandler.cpp:626-658).
		//
		// We skip the IsElevated() gate vanilla PS2 applies — for typical
		// loopback / single-viewer setups there's no untrusted second viewer to
		// defend against. Add the gate back if you allow remote / multi-viewer.

		// Resolution.Width + Resolution.Height: drives MatchViewportRes. Browser
		// sends one message with BOTH keys; we look up the partner from the
		// descriptor inside the Width handler so a partial message (just one of
		// the two) is rejected cleanly.
		SetCommandHandler(TEXT("Resolution.Width"),
			[](FString SourceId, FString Descriptor, FString WidthString)
			{
				bool bGotHeight = false;
				FString HeightString;
				UE::PixelStreaming2::ExtractJsonFromDescriptor(
					Descriptor, TEXT("Resolution.Height"), HeightString, bGotHeight);
				if (!bGotHeight)
				{
					UE_LOG(LogPixelStreaming2NativeMac, Verbose,
						TEXT("[Cmd/Resolution] missing Resolution.Height — ignoring"));
					return;
				}
				const int32 Width  = FCString::Atoi(*WidthString);
				const int32 Height = FCString::Atoi(*HeightString);
				if (Width < 1 || Height < 1)
				{
					UE_LOG(LogPixelStreaming2NativeMac, Warning,
						TEXT("[Cmd/Resolution] invalid dims %dx%d — ignoring"), Width, Height);
					return;
				}
				const FString Cmd = FString::Printf(TEXT("r.SetRes %dx%dw"), Width, Height);
				UE_LOG(LogPixelStreaming2NativeMac, Log,
					TEXT("[Cmd/Resolution] %s"), *Cmd);
				if (GEngine)
				{
					GEngine->Exec(GEngine->GetWorld(), *Cmd);
				}
			});

		// ConsoleCommand: arbitrary `r.*` poke from the browser. Gated by the
		// PixelStreaming2.AllowPixelStreamingCommands CVar (set via Game.ini —
		// see project Saved/Config/Mac/Game.ini override).
		SetCommandHandler(TEXT("ConsoleCommand"),
			[](FString SourceId, FString Descriptor, FString ConsoleCommand)
			{
				if (!UPixelStreaming2PluginSettings::CVarInputAllowConsoleCommands.GetValueOnAnyThread())
				{
					UE_LOG(LogPixelStreaming2NativeMac, Verbose,
						TEXT("[Cmd/ConsoleCommand] blocked (CVarInputAllowConsoleCommands=false): %s"),
						*ConsoleCommand);
					return;
				}
				UE_LOG(LogPixelStreaming2NativeMac, Log,
					TEXT("[Cmd/ConsoleCommand] %s"), *ConsoleCommand);
				if (GEngine)
				{
					GEngine->Exec(GEngine->GetWorld(), *ConsoleCommand);
				}
			});

		UE_LOG(LogPixelStreaming2NativeMac, Log,
			TEXT("[InputHandler] Registered 17 message handlers + 2 command sub-handlers (Resolution, ConsoleCommand)"));
	}

	FMacInputHandler::~FMacInputHandler()
	{
		const uint64_t N = MessageCount.load();
		const uint64_t Malformed = MalformedMessageCount.load();
		UE_LOG(LogPixelStreaming2NativeMac, Log,
			TEXT("[InputHandler] FMacInputHandler dtor — lifetime msgs=%llu malformed=%llu unknown_handler=%llu"),
			N, Malformed, UnknownHandlerCount.load());
	}

	// ---- Mouse ---------------------------------------------------------------

	void FMacInputHandler::HandleOnMouseEnter(FMemoryReader Ar)
	{
		OnMouseEnter();
	}

	void FMacInputHandler::HandleOnMouseLeave(FMemoryReader Ar)
	{
		OnMouseLeave();
	}

	void FMacInputHandler::HandleOnMouseDown(FMemoryReader Ar)
	{
		TPayload<uint8, uint16, uint16> Payload(Ar);
		if (!CheckArchive(Ar, TEXT("MouseDown"), MalformedMessageCount)) return;

		EMouseButtons::Type Button = static_cast<EMouseButtons::Type>(Payload.Get<0>());
		FIntPoint ScreenLocation = ConvertFromNormalizedScreenLocation(
			FVector2D(Payload.Get<1>() / uint16_MAX, Payload.Get<2>() / uint16_MAX));
		OnMouseDown(Button, ScreenLocation);
	}

	void FMacInputHandler::HandleOnMouseUp(FMemoryReader Ar)
	{
		TPayload<uint8, uint16, uint16> Payload(Ar);
		if (!CheckArchive(Ar, TEXT("MouseUp"), MalformedMessageCount)) return;

		EMouseButtons::Type Button = static_cast<EMouseButtons::Type>(Payload.Get<0>());
		OnMouseUp(Button);
	}

	void FMacInputHandler::HandleOnMouseMove(FMemoryReader Ar)
	{
		TPayload<uint16, uint16, int16, int16> Payload(Ar);
		if (!CheckArchive(Ar, TEXT("MouseMove"), MalformedMessageCount)) return;

		FIntPoint ScreenLocation = ConvertFromNormalizedScreenLocation(
			FVector2D(Payload.Get<0>() / uint16_MAX, Payload.Get<1>() / uint16_MAX));
		FIntPoint Delta = ConvertFromNormalizedScreenLocation(
			FVector2D(Payload.Get<2>() / int16_MAX, Payload.Get<3>() / int16_MAX), /*bIncludeOffset=*/false);
		OnMouseMove(ScreenLocation, Delta);
	}

	void FMacInputHandler::HandleOnMouseWheel(FMemoryReader Ar)
	{
		TPayload<int16, uint16, uint16> Payload(Ar);
		if (!CheckArchive(Ar, TEXT("MouseWheel"), MalformedMessageCount)) return;

		FIntPoint ScreenLocation = ConvertFromNormalizedScreenLocation(
			FVector2D(Payload.Get<1>() / uint16_MAX, Payload.Get<2>() / uint16_MAX));
		const float SpinFactor = 1.0f / 120.0f;
		OnMouseWheel(ScreenLocation, Payload.Get<0>() * SpinFactor);
	}

	void FMacInputHandler::HandleOnMouseDoubleClick(FMemoryReader Ar)
	{
		TPayload<uint8, uint16, uint16> Payload(Ar);
		if (!CheckArchive(Ar, TEXT("MouseDouble"), MalformedMessageCount)) return;

		EMouseButtons::Type Button = static_cast<EMouseButtons::Type>(Payload.Get<0>());
		FIntPoint ScreenLocation = ConvertFromNormalizedScreenLocation(
			FVector2D(Payload.Get<1>() / uint16_MAX, Payload.Get<2>() / uint16_MAX));
		OnMouseDoubleClick(Button, ScreenLocation);
	}

	// ---- Keyboard ------------------------------------------------------------

	void FMacInputHandler::HandleOnKeyChar(FMemoryReader Ar)
	{
		TPayload<TCHAR> Payload(Ar);
		if (!CheckArchive(Ar, TEXT("KeyPress"), MalformedMessageCount)) return;
		OnKeyChar(Payload.Get<0>());
	}

	void FMacInputHandler::HandleOnKeyDown(FMemoryReader Ar)
	{
		TPayload<uint8, uint8> Payload(Ar);
		if (!CheckArchive(Ar, TEXT("KeyDown"), MalformedMessageCount)) return;

		const uint8 KeyCode = Payload.Get<0>();
		const bool  bIsRepeat = Payload.Get<1>() != 0;
		const FKey* AgnosticKey = UE::PixelStreaming2Input::JavaScriptKeyCodeToFKey[KeyCode];
		if (!AgnosticKey)
		{
			// Browser sent a key code we don't have a mapping for — silently ignore.
			// Unknown codes are usually navigator-specific extras, not bugs.
			return;
		}
		if (FilterKey(*AgnosticKey))
		{
			OnKeyDown(*AgnosticKey, bIsRepeat);
		}
	}

	void FMacInputHandler::HandleOnKeyUp(FMemoryReader Ar)
	{
		TPayload<uint8> Payload(Ar);
		if (!CheckArchive(Ar, TEXT("KeyUp"), MalformedMessageCount)) return;

		const uint8 KeyCode = Payload.Get<0>();
		const FKey* AgnosticKey = UE::PixelStreaming2Input::JavaScriptKeyCodeToFKey[KeyCode];
		if (!AgnosticKey) return;
		if (FilterKey(*AgnosticKey))
		{
			OnKeyUp(*AgnosticKey);
		}
	}

	// ---- Touch ---------------------------------------------------------------

	void FMacInputHandler::HandleOnTouchStarted(FMemoryReader Ar)
	{
		TPayload<uint8> Header(Ar);
		if (!CheckArchive(Ar, TEXT("TouchStart"), MalformedMessageCount)) return;

		const uint8 NumTouches = Header.Get<0>();
		// Sanity-cap — a malformed message claiming 255 touches would otherwise eat
		// 255 * 6 bytes from Ar even though Ar might be much shorter.
		const uint8 SafeNumTouches = NumTouches > 20 ? 20 : NumTouches;
		for (uint8 i = 0; i < SafeNumTouches; ++i)
		{
			TPayload<uint16, uint16, uint8, uint8, uint8> Touch(Ar);
			if (!CheckArchive(Ar, TEXT("TouchStart.touch"), MalformedMessageCount)) return;
			if (Touch.Get<4>() == 0) continue; // not valid
			FIntPoint TouchLocation = ConvertFromNormalizedScreenLocation(
				FVector2D(Touch.Get<0>() / uint16_MAX, Touch.Get<1>() / uint16_MAX));
			OnTouchStarted(TouchLocation, Touch.Get<2>(), Touch.Get<3>() / 255.0f);
		}
	}

	void FMacInputHandler::HandleOnTouchMoved(FMemoryReader Ar)
	{
		TPayload<uint8> Header(Ar);
		if (!CheckArchive(Ar, TEXT("TouchMove"), MalformedMessageCount)) return;

		const uint8 NumTouches = Header.Get<0>();
		const uint8 SafeNumTouches = NumTouches > 20 ? 20 : NumTouches;
		for (uint8 i = 0; i < SafeNumTouches; ++i)
		{
			TPayload<uint16, uint16, uint8, uint8, uint8> Touch(Ar);
			if (!CheckArchive(Ar, TEXT("TouchMove.touch"), MalformedMessageCount)) return;
			if (Touch.Get<4>() == 0) continue;
			FIntPoint TouchLocation = ConvertFromNormalizedScreenLocation(
				FVector2D(Touch.Get<0>() / uint16_MAX, Touch.Get<1>() / uint16_MAX));
			OnTouchMoved(TouchLocation, Touch.Get<2>(), Touch.Get<3>() / 255.0f);
		}
	}

	void FMacInputHandler::HandleOnTouchEnded(FMemoryReader Ar)
	{
		TPayload<uint8> Header(Ar);
		if (!CheckArchive(Ar, TEXT("TouchEnd"), MalformedMessageCount)) return;

		const uint8 NumTouches = Header.Get<0>();
		const uint8 SafeNumTouches = NumTouches > 20 ? 20 : NumTouches;
		for (uint8 i = 0; i < SafeNumTouches; ++i)
		{
			TPayload<uint16, uint16, uint8, uint8, uint8> Touch(Ar);
			if (!CheckArchive(Ar, TEXT("TouchEnd.touch"), MalformedMessageCount)) return;
			// Per FRTCInputHandler, we always fire End events regardless of validity
			// so input state doesn't get stuck "down".
			FIntPoint TouchLocation = ConvertFromNormalizedScreenLocation(
				FVector2D(Touch.Get<0>() / uint16_MAX, Touch.Get<1>() / uint16_MAX));
			OnTouchEnded(TouchLocation, Touch.Get<2>());
		}
	}

	// ---- App-level: UIInteraction / Command / TextboxEntry -------------------

	void FMacInputHandler::HandleUIInteraction(FMemoryReader Ar)
	{
		// The UIInteraction wire format is [u8 id=50][u16 strLen][utf16 string].
		// By the time we get here, the [u8 id] has already been stripped by
		// FPixelStreaming2InputHandler::OnMessage. So Ar starts with the [u16 strLen].
		//
		// In FRTCInputHandler this is a no-op stub; FPixelStreaming2Module overrides
		// the registration to dispatch to UPixelStreaming2Input components. We do that
		// dispatch ourselves here to keep the UIInteraction-descriptor path independent
		// of any PS2RTC module / EpicRtc setup.
		const int64 TotalSize = Ar.TotalSize();
		if (TotalSize < 2)
		{
			MalformedMessageCount.fetch_add(1, std::memory_order_relaxed);
			return;
		}

		FString Descriptor;
		// PS protocol stores the string as UTF-16 with a uint16 length prefix.
		// FRTCInputHandler does the same parse via FMemoryReader::Serialize.
		Descriptor.GetCharArray().SetNumUninitialized(TotalSize / 2 + 1);
		Ar.Serialize(Descriptor.GetCharArray().GetData(), TotalSize);
		if (Ar.IsError())
		{
			MalformedMessageCount.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		// The first uint16 (2 bytes / 1 TCHAR) is the length — strip it.
		Descriptor = Descriptor.Mid(1);

		UE_LOG(LogPixelStreaming2NativeMac, Log,
			TEXT("[Input/UIInteraction] descriptor='%s'"), *Descriptor);

		// Dispatch to InputComponents on the game thread.
		FString DescriptorCopy = Descriptor;
		AsyncTask(ENamedThreads::GameThread, [DescriptorCopy]() {
			int32 NumHit = 0;
			UE::PixelStreaming2::InputComponents.Apply(
				[&DescriptorCopy, &NumHit](uintptr_t Key, UPixelStreaming2Input* Comp) {
					if (Comp)
					{
						Comp->OnInputEvent.Broadcast(DescriptorCopy);
						++NumHit;
					}
				});
			if (NumHit == 0)
			{
				UE_LOG(LogPixelStreaming2NativeMac, Warning,
					TEXT("[Input/UIInteraction] no UPixelStreaming2Input components — descriptor went nowhere"));
			}
			else
			{
				UE_LOG(LogPixelStreaming2NativeMac, Verbose,
					TEXT("[Input/UIInteraction] dispatched to %d InputComponent(s)"), NumHit);
			}
		});
	}

	void FMacInputHandler::HandleOnCommand(FString SourceId, FMemoryReader Ar)
	{
		// Wire format: [u16 strLen prefix][utf16 string of JSON].
		const int64 TotalSize = Ar.TotalSize();
		if (TotalSize < 2)
		{
			MalformedMessageCount.fetch_add(1, std::memory_order_relaxed);
			return;
		}

		FString Res;
		Res.GetCharArray().SetNumUninitialized(TotalSize / 2 + 1);
		Ar.Serialize(Res.GetCharArray().GetData(), TotalSize);
		if (Ar.IsError())
		{
			MalformedMessageCount.fetch_add(1, std::memory_order_relaxed);
			return;
		}

		FString Descriptor = Res.Mid(MessageHeaderOffset);
		UE_LOG(LogPixelStreaming2NativeMac, Verbose, TEXT("[Input/Command] %s"), *Descriptor);

		// Walk registered command handlers and dispatch the first match.
		for (auto& Pair : CommandHandlers)
		{
			FString CommandValue;
			bool bSuccess = false;
			UE::PixelStreaming2::ExtractJsonFromDescriptor(Descriptor, Pair.Key, CommandValue, bSuccess);
			if (bSuccess)
			{
				Pair.Value(SourceId, Descriptor, CommandValue);
				return;
			}
		}
	}

	void FMacInputHandler::HandleOnTextboxEntry(FMemoryReader Ar)
	{
		const int64 TotalSize = Ar.TotalSize();
		if (TotalSize < 2)
		{
			MalformedMessageCount.fetch_add(1, std::memory_order_relaxed);
			return;
		}

		FString Res;
		Res.GetCharArray().SetNumUninitialized(TotalSize / 2 + 1);
		Ar.Serialize(Res.GetCharArray().GetData(), TotalSize);
		if (Ar.IsError())
		{
			MalformedMessageCount.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		FString Text = Res.Mid(1);

		if (!FSlateApplication::IsInitialized()) return;

		FSlateApplication::Get().ForEachUser([this, Text](FSlateUser& User) {
			TSharedPtr<SWidget> FocusedWidget = User.GetFocusedWidget();
			if (!FocusedWidget.IsValid()) return;

			const bool bIsEditable     = FocusedWidget->GetType() == TEXT("SEditableText");
			const bool bIsMultiLine    = FocusedWidget->GetType() == TEXT("SMultiLineEditableText");
			if (!bIsEditable && !bIsMultiLine) return;

			if (bIsEditable)
			{
				SEditableText* TextBox = static_cast<SEditableText*>(FocusedWidget.Get());
				TextBox->SetText(FText::FromString(Text));
			}
			else
			{
				SMultiLineEditableText* TextBox = static_cast<SMultiLineEditableText*>(FocusedWidget.Get());
				TextBox->SetText(FText::FromString(Text));
			}

			// Synth Enter so OnTextCommitted fires (matches FRTCInputHandler behavior).
			const uint32* KeyPtr = nullptr;
			const uint32* CharPtr = nullptr;
			FInputKeyManager::Get().GetCodesFromKey(EKeys::Enter, KeyPtr, CharPtr);
			const uint32 Key = KeyPtr ? *KeyPtr : 0;
			const uint32 Char = CharPtr ? *CharPtr : 0;
			if ((Key != 0 || Char != 0) && MessageHandler.IsValid())
			{
				MessageHandler->OnKeyDown((int32)Key, (int32)Char, false);
				MessageHandler->OnKeyUp((int32)Key, (int32)Char, false);
			}
		});
	}
} // namespace UE::PixelStreaming2NativeMac
