// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Foton Labs
//
// Sibling module to PixelStreaming2RTC. Registers a second IPixelStreaming2StreamerFactory
// keyed by Type="NativeMac". Selected by setting the CVar PixelStreaming2.DefaultStreamerType
// to "NativeMac" (DefaultEngine.ini: [/Script/PixelStreaming2Settings.PixelStreaming2PluginSettings]
// DefaultStreamerType=NativeMac).
//
// Replaces the closed epicrtc.dylib path with: UE's vendored libwebrtc (the "WebRTC" UBT
// module — ships at Engine/Source/ThirdParty/WebRTC/5414/Lib/Mac/Release/libwebrtc.a) +
// our own VideoToolbox H264 encoder plugged in via webrtc::VideoEncoderFactory.
//
// IMPORTANT: We use UE's bundled libwebrtc directly — NOT epicrtc. PS2's "EpicRtc"
// ThirdParty dep is intentionally absent from this Build.cs.

using UnrealBuildTool;

public class PixelStreaming2NativeMac : ModuleRules
{
    public PixelStreaming2NativeMac(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        bEnableObjCAutomaticReferenceCounting = false;

        PublicDependencyModuleNames.AddRange(new string[]
        {
            "Core",
            "CoreUObject",
            "Engine",
            "PixelStreaming2Core",
            "PixelStreaming2Input",
            "PixelStreaming2Settings",
            "WebRTC", // UE's vendored libwebrtc 5414 — provides webrtc::PeerConnection etc.
        });

        PrivateDependencyModuleNames.AddRange(new string[]
        {
            "ApplicationCore",
            "InputCore",
            "Json",
            "Renderer",
            "RenderCore",
            "RHI",
            "Slate",
            "SlateCore",
            "AudioMixer",
            "WebSockets",
            "Sockets",
            "HTTP",
            "DeveloperSettings",
            "PixelCapture",
            "PixelStreaming2",
            "PixelStreaming2Servers",
        });

        // For MacInputHandler — we replicate FRTCInputHandler's setup (protocols
        // + handler registrations) in our own subclass of FPixelStreaming2InputHandler.
        // We can NOT depend on PixelStreaming2RTC because that transitively pulls in
        // the closed EpicRtc library, which defeats our libwebrtc architecture.
        // Instead, point at the relevant Internal/ folders so we can include the
        // base class + TPayload + JavaScript key map + InputComponents thread-safe-map.
        PrivateIncludePaths.AddRange(new string[]
        {
            System.IO.Path.Combine(PluginDirectory, "../PixelStreaming2/Source/PixelStreaming2Input/Internal"),
            System.IO.Path.Combine(PluginDirectory, "../PixelStreaming2/Source/PixelStreaming2/Internal"),
        });

        // Apple-only module.
        if (!Target.IsInPlatformGroup(UnrealPlatformGroup.Apple))
        {
            throw new BuildException("PixelStreaming2NativeMac is only buildable on Apple platforms");
        }

        AddEngineThirdPartyPrivateStaticDependencies(Target, "MetalCPP");

        // libwebrtc 5414 doesn't statically bundle Opus / VP8/VP9 / OpenSSL —
        // PS2RTC pulls these in too. Without these the final link fails with
        // undefined _opus_*, _vpx_*, _SSL_* symbols.
        AddEngineThirdPartyPrivateStaticDependencies(Target, "OpenSSL");
        AddEngineThirdPartyPrivateStaticDependencies(Target, "libOpus");
        AddEngineThirdPartyPrivateStaticDependencies(Target, "LibVpx");

        // VideoToolbox + CoreVideo + IOSurface for the encoder path.
        PublicFrameworks.AddRange(new string[]
        {
            "VideoToolbox",
            "CoreMedia",
            "CoreVideo",
            "IOSurface",
            "Metal",
            "QuartzCore",
        });

        // libwebrtc on Mac needs a few defines to enable its Apple-platform code paths.
        // These match PS2RTC's expectations.
        PublicDefinitions.AddRange(new string[]
        {
            "WEBRTC_POSIX=1",
            "WEBRTC_MAC=1",
            "ABSL_ALLOCATOR_NOTHROW=1",
        });

        // libwebrtc 5414 headers use abseil — silence warnings from third-party.
        bEnableUndefinedIdentifierWarnings = false;
    }
}
