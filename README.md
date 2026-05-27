# PixelStreaming2NativeMac

> Pixel Streaming that actually works on Apple Silicon.

An Unreal Engine 5.7 plugin that replaces Epic's broken-on-M3/M4 Mac Pixel Streaming path with a VideoToolbox + libwebrtc backend. Drops in alongside Epic's `PixelStreaming2` plugin as a sibling streamer factory (**no engine modifications, no fork**) and is selected at runtime via a single CVar.

The wire protocol is unchanged (Pixel Streaming `SIGNALLING_VERSION 1.3.0`), so any existing PS frontend SDK works without modification.

## The problem

Epic's stock `PixelStreaming2` Mac path crashes on M3 and M4 Apple Silicon with an `RHI.cpp:1764` SRV assertion inside `FVideoProducerBackBuffer::OnBackBufferReady`. The Mac swap-chain backbuffer is created with flags `0x40001` (`RenderTargetable + Presentable`), with no `ShaderResource`. Any downstream shader pass that samples it asserts and crashes. On chips where the assertion doesn't fire immediately, the result is uniformly dark frames at the browser (the well-known "PixelStreaming is broken on M3/M4 Macs" symptom).

The obvious fix, adding `RenderTargetable` to PS2's intermediate textures, is blocked by a separate `MetalRHI` assertion: `CPUReadback` and `RenderTargetable` are mutually exclusive on Metal. Both paths are unfixable from inside Epic's code.

This plugin escapes through the architectural seam Epic already designed: `IPixelStreaming2StreamerFactory` is registered as an `IModularFeature`, with the active factory selected by a CVar. We register a second factory keyed `Type = "NativeMac"`, own our own capture + encoder path, and leave Epic's `DefaultRtc` untouched.

## What it does

| Component | Replaces | Why |
|---|---|---|
| `FMacBackBufferProducer` | Epic's `FVideoProducerBackBuffer` | Hardware-blits the Slate backbuffer (`RHICmdList.CopyTexture`, matching format → no shader, no SRV-on-source) into a pool of intermediates allocated with `RenderTargetable \| ShaderResource`. The M3/M4 crash is impossible because we own the flags. |
| `FMacVTH264Encoder` | Epic's `epicrtc` H264 encoder | Direct `VTCompressionSession` wrapper plugged into libwebrtc via `webrtc::VideoEncoderFactory`. Hardware-accelerated H264 ConstrainedBaseline 3.1. Auto-falls back from low-latency to legacy rate-control if the chip reports SW for low-latency. |
| `FMacWebRTCFactory` | Closed `libepicrtc.a` | Builds a real `webrtc::PeerConnectionFactory` from UE's vendored libwebrtc 5414 (the `WebRTC` UBT module). No closed binaries, full visibility into negotiation. |
| `FMacWebRTCPeer` | Epic's per-player peer | `AddTrack(video, {streamLabel})` for correct `a=sendonly` answer SDP. DataChannel observer forwards bytes directly to `FMacInputHandler->OnMessage`. |
| `FMacInputHandler` | Vanilla `FPixelStreaming2InputHandler` | Subclasses `FPixelStreaming2InputHandler` and sets `ToStreamerProtocol`/`FromStreamerProtocol` in the ctor (the public `CreateInputHandler` skips this, so calling `RegisterMessageHandler` on a vanilla handler crashes at `SharedPointer.h:1112`). Registers 17 message handlers covering mouse, keyboard, touch, UIInteraction, Command, TextboxEntry. |
| `FNativeMacSignaller` | Epic's signalling client | PS-protocol WebSocket client over UE's `IWebSocket`. Exponential reconnect backoff. |
| `FMacBackgroundRender` | (no equivalent) | Sets three CVars + grabs an `NSProcessInfo` activity token so UE keeps rendering at full rate when its window is hidden, minimized, off-screen, or behind another app. Critical when running UE invisibly. |

Reused from Epic, unchanged:
- `IPixelStreaming2Module` lifecycle, `OnReady` hook
- `UE::PixelStreaming2::FVideoCapturer` and its `FPixelCaptureCapturerMultiFormat` orchestration (I420 conversion)
- `UPixelStreaming2Input` components in the world (we just bypass the broken `CreateInputHandler` factory)
- Wilbur signalling server (or any PS-protocol-compatible signaller)
- Frontend SDKs (`@epicgames-ps/lib-pixelstreamingfrontend-ue5.x`, Tensorworks SDK, anything that speaks SIGNALLING_VERSION 1.3.0)

## Requirements

| Requirement | Notes |
|---|---|
| Unreal Engine | **5.7** (uses the `WebRTC` UBT module at `Engine/Source/ThirdParty/WebRTC/5414/`) |
| Platform | **macOS 14+, Apple Silicon (M1–M5)** |
| PS2 plugin | Epic's `PixelStreaming2` must be enabled in the project (we depend on it for the streamer factory seam, the input components, and the PixelCapture I420 pipeline) |
| Wilbur or compatible signaller | This plugin doesn't ship a signalling server. Use Epic's `lib-pixelstreamingsignalling-ue5.x` or any PS-protocol-1.3.0 server. |

## Installation

1. Drop this folder into your UE project under `Plugins/`:
   ```
   YourProject/Plugins/PixelStreaming2NativeMac/
   ```

2. Enable it in `YourProject.uproject` alongside `PixelStreaming2`:
   ```jsonc
   {
     "Plugins": [
       { "Name": "PixelStreaming2", "Enabled": true },
       {
         "Name": "PixelStreaming2NativeMac",
         "Enabled": true,
         "SupportedTargetPlatforms": ["Mac"]
       }
     ]
   }
   ```

3. The plugin force-sets `PixelStreaming2.DefaultStreamerType = NativeMac` from code in `StartupModule`, so no `.ini` change is strictly required. If you want to be explicit (or pin it for editor sessions), add to `Config/DefaultEngine.ini`:
   ```ini
   [/Script/PixelStreaming2Settings.PixelStreaming2PluginSettings]
   DefaultStreamerType=NativeMac
   ```

4. Launch UE with the usual PS args:
   ```bash
   YourGame.app/Contents/MacOS/YourGame \
       -PixelStreamingURL=ws://localhost:8888 \
       -PixelStreamingID=DefaultStreamer \
       -RenderOffScreen \
       -ResX=1920 -ResY=1080
   ```

5. Watch the log for the marker line:
   ```
   LogPixelStreaming2NativeMac: VT session created 1920x1080 @ 30fps, target N kbps,
     hardware_accelerated=YES, rate_control=LOW_LATENCY (frame-level, smooth), keyframe_interval=150f
   ```
   `hardware_accelerated=YES` is the proof that VideoToolbox lit up the encoder block on this chip.

To temporarily fall back to Epic's stock path (for A/B testing):
```bash
-PixelStreaming2.DefaultStreamerType=DefaultRtc
```

## Architecture

```
Slate backbuffer  (RenderTargetable + Presentable, no SRV)
        │
        │ OnBackBufferReadyToPresent (render thread)
        ▼
FMacBackBufferProducer
        │  pool-allocated intermediate (RenderTargetable + ShaderResource)
        │  RHICmdList.CopyTexture (hardware blit, matching format)
        ▼
Intermediate texture (sampleable)
        │  Epic's FVideoCapturer → FPixelCaptureCapturerRHIToI420CPU
        ▼
FNativeMacStreamer::OnFrameCaptureComplete
        │  webrtc::I420Buffer::Copy
        ▼
FMacVideoTrackSource::PushI420
        │  libwebrtc broadcaster
        ▼
FMacVTH264Encoder::Encode  (libwebrtc encoder thread)
        │  I420 → NV12 CVPixelBuffer
        │  VTCompressionSessionEncodeFrame
        ▼  (VT callback thread)
FMacVTH264Encoder::HandleEncodedSample
        │  AVCC → Annex-B framing, prepend SPS/PPS on keyframes
        ▼
libwebrtc RTP packetizer + SRTP + UDP
        ▼
Browser <video>
```

Input flows in reverse along the DataChannel: browser → `FMacWebRTCPeer::OnMessage` → `AsyncTask(GameThread)` → `FMacInputHandler::OnMessage` → base-class dispatch into Slate + `UPixelStreaming2Input` components.

## File layout

```
PixelStreaming2NativeMac/
├── PixelStreaming2NativeMac.uplugin
└── Source/PixelStreaming2NativeMac/
    ├── PixelStreaming2NativeMac.Build.cs
    ├── Public/
    │   └── IPixelStreaming2NativeMacModule.h
    └── Private/
        ├── PixelStreaming2NativeMacModule.{cpp,h}   Bootstrap + force CVar
        ├── NativeMacStreamerFactory.{cpp,h}          Factory keyed Type="NativeMac"
        ├── NativeMacStreamer.{cpp,h}                 IPixelStreaming2Streamer impl
        ├── MacBackBufferProducer.{cpp,h}             Slate backbuffer → hardware blit
        ├── MacWebRTCFactory.{mm,h}                   libwebrtc PCF + threads + no-op ADM
        ├── MacWebRTCPeer.{mm,h}                      Per-player PeerConnection + DataChannel
        ├── MacVTH264Encoder.{mm,h}                   VTCompressionSession ← webrtc::VideoEncoder
        ├── MacVTH264EncoderFactory.{mm,h}            Advertises H264 only
        ├── MacVideoTrackSource.h                     rtc::AdaptedVideoTrackSource
        ├── MacInputHandler.{cpp,h}                   FPixelStreaming2InputHandler subclass
        ├── MacBackgroundRender.{mm,h}                CVars + App Nap defeat
        ├── NativeMacSignaller.{cpp,h}                PS-protocol WS client
        └── NativeMacLogging.h                        LogPixelStreaming2NativeMac
```

## Known gotchas

- **Project-local override of the engine PS2 plugin.** If your project has its own `Plugins/PixelStreaming2/`, UAT staging can ship the engine's stock `.uplugin` instead of yours. This plugin is a separately-named sibling (`PixelStreaming2NativeMac`), so it avoids that hazard, but make sure your `.uproject` actually enables it for the Mac target with `SupportedTargetPlatforms: ["Mac"]`.
- **`bEnableObjCAutomaticReferenceCounting = false`** in `Build.cs`. The `.mm` files manage retain/release manually. If you add new ObjC code, retain stored references explicitly and balance them.
- **`AudioDeviceModule::Create()` is not exported** from UE's vendored `libwebrtc.a` build. We provide `FNoOpAudioDeviceModule` derived from `webrtc::webrtc_impl::AudioDeviceModuleDefault<>` (see `MacWebRTCFactory.mm`). Audio is intentionally not yet wired through libwebrtc.
- **libwebrtc 5414 in UE 5.7 does not include H265 (`kVideoCodecH265`).** HEVC support would require rebuilding libwebrtc or upgrading to a UE version that ships an H265-enabled libwebrtc build.
- **Headless rendering** needs `-RenderOffScreen` on the UE command line in addition to the CVar block this plugin installs. The CVars defeat Slate / game-thread throttling; `-RenderOffScreen` swaps `CAMetalLayer` for an offscreen FBO that doesn't depend on a window being composed.

## Status

| Capability | Status |
|---|---|
| Video: H264 Constrained Baseline 3.1, HW-accelerated VT | Working |
| Video: low-latency rate control with auto-fallback to legacy | Working |
| Input: mouse, keyboard, touch, UIInteraction, Command, TextboxEntry | Working |
| Headless / hidden-window rendering | Working |
| Editor + `-game` mode | Validated on M5 Max + M4 |
| UAT-packaged `.app` | Validated on M4 with the Foton Labs ship pipeline; your packaging mileage may vary |
| Audio (UE Submix → libwebrtc ADM) | Not implemented |
| Zero-copy IOSurface → VideoToolbox | Not implemented; encoder has the dispatch seam stubbed for it |
| HEVC | Blocked on libwebrtc 5414 lacking `kVideoCodecH265` |
| Gamepad / XR input | Intentionally skipped; easy to add as a subclass extension |

## Background

The M3/M4 dark-frame bug took roughly a week to isolate, working down from "the WebRTC pipeline reports completely healthy but every decoded frame is uniformly black or the UE background clear-color." Elimination chain ruled out: signalling server, frontend SDK version (5.6 vs 5.7), Electron renderer wrapping, `-RenderOffScreen` flag, the `PixelStreaming.UseMediaCapture` CVar (both code paths produce dark frames), Mac quarantine xattr, and hardened-runtime / signing issues. What's left is Epic's Mac-specific texture-flag code in the legacy + PS2 paths.

This plugin started as a Swift sidecar prototype using `ScreenCaptureKit` (capture from outside UE) to prove the underlying technique: Apple's blessed frameworks beat Epic's Mac-specific RHI code on every chip we tested. That prototype validated end-to-end VT-in-libwebrtc and the custom H264 encoder design. Once the technique was proven, we ported the encoder + signaller into a UE plugin because in-process is simpler than IPC and SCKit can't capture hidden / off-screen windows (the killer constraint for invisible-UE deployments). This plugin is the result.

## License

MIT. See [`LICENSE`](LICENSE).

Portions are patterned on or interoperate with Epic Games' PixelStreaming2 plugin shipped with Unreal Engine; see [`NOTICE`](NOTICE) for details.

## Acknowledgments

- **Epic Games** for the PixelStreaming2 plugin and the explicit `IPixelStreaming2StreamerFactory` extension seam. This plugin exists because Epic designed PS2 to be extended without forking. The Wilbur signalling server and reference frontend SDKs in [PixelStreamingInfrastructure](https://github.com/EpicGamesExt/PixelStreamingInfrastructure) make wire-compatible interop possible.
- **Apple** for `ScreenCaptureKit`, `VideoToolbox`, and Metal, the building blocks that make this approach work uniformly across every Apple Silicon chip generation.
- **LiveKit** for maintaining a working `webrtc-xcframework` Swift package, which the original prototype was built against.
