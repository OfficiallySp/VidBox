using System.Diagnostics;
using System.Text.Json.Nodes;

namespace VidBox.UI.Native;

/// <summary>
/// Stands in for the engine library with VIDBOX_SIMULATE=1, to work on the UI without the hardware it needs (the
/// video engine is Windows-only, and frame generation needs an NVIDIA or AMD GPU). It answers the same commands and
/// returns state in the same JSON shape as BuildState in src/vidbox_api.cpp, as if a session were running, with
/// made-up numbers and no video. It's for the UI only, not for checking the engine (scripts/macos-check.sh does that).
///
/// VIDBOX_SIMULATE_GPU picks the GPU it pretends to have: amd (default: the D3D11 path with AMD FRC), nvidia (the CUDA
/// path with NVIDIA VFG and VSR) or intel (the D3D11 path without frame generation).
/// </summary>
internal sealed class SimulatedEngine
{
    private readonly object _lock = new();
    private readonly Stopwatch _clock = Stopwatch.StartNew();
    private readonly Random _rng = new(7);
    private readonly JsonObject _settings = DefaultSettings();
    private readonly string _gpu;
    private string _screen = "login";
    private double _connectedAt = -1;   // "connecting" until then
    private string _loginError = "";
    private string _toast = "";
    private double _toastUntil;
    private bool _devicesScanned;
    private bool _passwordSaved;

    public SimulatedEngine(string? gpu)
    {
        _gpu = gpu?.ToLowerInvariant() is "nvidia" or "intel" ? gpu.ToLowerInvariant() : "amd";
    }

    private double Now => _clock.Elapsed.TotalSeconds;
    private bool Cuda => _gpu == "nvidia";
    private bool CaptureMode => (int?)_settings["mode"] == 1;
    private bool Bool(string key) => _settings[key] is JsonValue v && v.TryGetValue(out bool b) && b;

    private void Toast(string text, double seconds = 3)
    {
        _toast = text;
        _toastUntil = Now + seconds;
    }

    // ------------------------------------------------------------------ commands (RunCommand in vidbox_api.cpp)

    public void Command(JsonObject c)
    {
        lock (_lock)
        {
            string cmd = (string?)c["cmd"] ?? "";
            switch (cmd)
            {
                case "setSettings":
                    if (c["values"] is JsonObject values)
                        foreach (var (key, value) in values)
                        {
                            if (key is "password" or "rememberPassword" or "certPin" || !_settings.ContainsKey(key)) continue;
                            if (key == "gpuBackend" && !JsonNode.DeepEquals(_settings[key], value))
                                Toast("Restart VidBox to switch the GPU path", 5);
                            _settings[key] = value?.DeepClone();
                        }
                    break;
                case "login":
                case "loginSaved":
                    if (_screen != "login") break;
                    if (cmd == "login" && string.IsNullOrWhiteSpace((string?)c["host"]))
                    {
                        _loginError = "Enter the KVM address";
                        break;
                    }
                    if (c["host"] is JsonNode host) _settings["host"] = host.DeepClone();
                    if (c["user"] is JsonNode user) _settings["user"] = user.DeepClone();
                    if (cmd == "login" && (bool?)c["remember"] == true) _passwordSaved = true;
                    _loginError = "";
                    _screen = "connecting";
                    _connectedAt = Now + 1.2;
                    break;
                case "startCapture":
                    if (_screen == "login") _screen = "main";
                    break;
                case "logout":
                    _screen = "login";
                    _devicesScanned = false;
                    break;
                case "forgetPassword":
                    _passwordSaved = false;
                    Toast("Saved password removed");
                    break;
                case "refreshDevices":
                    _devicesScanned = true;
                    break;
                case "selectDevice":
                    _settings["captureLink"] = (string?)c["link"] ?? "";
                    _settings["captureName"] = (string?)c["link"] == "sim-capture-2" ? "Simulated 4K60 Pro" : "Simulated USB3 HDMI Capture";
                    break;
                case "setCaptureFormat":
                    break;
                case "paste":
                    Toast("Typing text...");
                    break;
                case "atx":
                    Toast($"ATX {(string?)c["button"]} (simulated)");
                    break;
            }
        }
    }

    // ------------------------------------------------------------------ state (BuildState in vidbox_api.cpp)

    public string State()
    {
        lock (_lock)
        {
            double now = Now;
            if (_screen == "connecting" && now >= _connectedAt) _screen = "main";
            if (_toastUntil > 0 && now > _toastUntil) { _toast = ""; _toastUntil = 0; }
            if (CaptureMode && _screen == "login" && !_devicesScanned) _devicesScanned = true;
            if (CaptureMode && ((string?)_settings["captureLink"] ?? "").Length == 0)
            {
                _settings["captureLink"] = "sim-capture-1";
                _settings["captureName"] = "Simulated USB3 HDMI Capture";
            }

            bool main = _screen == "main";
            bool fgAvailable = _gpu != "intel";
            bool fg = main && fgAvailable && Bool("fgEnabled");
            bool sr = main && Cuda && Bool("srEnabled");
            double jitter() => (_rng.NextDouble() - 0.5) * 0.4;
            double refresh = 60;
            double game = main ? 30 + jitter() : 0;
            double output = !main ? 0 : !fg ? game : Cuda ? refresh : 2 * game;
            int outH = sr ? ((int?)_settings["srTarget"] == 0 ? 1440 : 2160) : 1080;
            int outW = outH * 16 / 9;

            JsonObject settings = (JsonObject)_settings.DeepClone();
            settings.Remove("password");

            var formats = new JsonArray(Format("NV12", 1920, 1080, 60), Format("YUY2", 1920, 1080, 60),
                                        Format("MJPG", 3840, 2160, 30), Format("NV12", 1280, 720, 60));
            var state = new JsonObject
            {
                ["events"] = new JsonArray(),
                ["apiVersion"] = 1,
                ["platform"] = "simulated",
                ["engineAvailable"] = true,
                ["canRememberPassword"] = true,
                ["screen"] = _screen,
                ["settings"] = settings,
                ["passwordSaved"] = _passwordSaved,
                ["certPinned"] = main && !CaptureMode,
                ["certPinShort"] = "5f1c0de2a7b39e44",
                ["loginError"] = _loginError,
                ["certMismatch"] = false,
                ["fatalError"] = "",
                ["toast"] = _toast,
                ["gpu"] = _gpu switch
                {
                    "nvidia" => "NVIDIA GeForce RTX 4070 (simulated)",
                    "intel" => "Intel Arc A770 (simulated)",
                    _ => "AMD Radeon RX 7800 XT (simulated)",
                },
                ["gpuVendor"] = _gpu,
                ["gpuBackend"] = Cuda ? "cuda" : "d3d11",
                ["tearingSupported"] = true,
                ["vfxAvailable"] = Cuda,
                ["vfxSdkDir"] = Cuda ? @"C:\VidBox\vfx (simulated)" : "",
                ["vsrModes"] = new JsonArray("Bicubic (no AI)", "Low", "Medium", "High", "Ultra", "High bitrate - Low",
                    "High bitrate - Medium", "High bitrate - High", "High bitrate - Ultra", "Streaming artifacts - Medium",
                    "Streaming artifacts - Ultra", "Denoise only - Low", "Denoise only - Medium", "Denoise only - High",
                    "Denoise only - Ultra", "Deblur only - Low", "Deblur only - Medium", "Deblur only - High",
                    "Deblur only - Ultra"),
                ["frameGen"] = new JsonObject
                {
                    ["provider"] = Cuda ? "nvidia" : "amd",
                    ["available"] = fgAvailable,
                    ["fixedMultiplier"] = Cuda ? 0 : 2,
                    ["status"] = _gpu switch
                    {
                        "nvidia" => @"NVIDIA Video Effects SDK C:\VidBox\vfx (simulated)",
                        "intel" => "AMD AMF runtime not found (frame generation needs an AMD GPU with a current driver)",
                        _ => "AMF runtime 1.4.36 (simulated)",
                    },
                },
                ["hasVideo"] = false,
                ["videoMessage"] = new JsonObject
                {
                    ["title"] = main ? "Simulated engine: no video" : "",
                    ["lines"] = main
                        ? new JsonArray("The video engine (VidBoxCore.dll) runs on Windows only.",
                                        "This is the UI with a simulated engine: the panels, settings and numbers work, the picture doesn't.")
                        : new JsonArray(),
                    ["retry"] = false,
                },
                ["kvm"] = new JsonObject
                {
                    ["running"] = main && !CaptureMode, ["eventsConnected"] = main, ["mediaConnected"] = main,
                    ["mediaError"] = "", ["sourceOnline"] = main, ["width"] = 1920, ["height"] = 1080,
                    ["capturedFps"] = 60, ["h264Bitrate"] = 8000, ["h264Gop"] = 60, ["mouseAbsolute"] = true,
                    ["hasRelativeMouse"] = true, ["mouseCaptured"] = false, ["capsLock"] = false,
                    ["keyboardOnline"] = main, ["mouseOnline"] = main, ["atxEnabled"] = true, ["atxPowerLed"] = main,
                    ["atxHddLed"] = false, ["audioConnected"] = main, ["audioState"] = main ? "connected" : "",
                    ["audioError"] = "",
                },
                ["capture"] = new JsonObject
                {
                    ["running"] = main && CaptureMode, ["opened"] = main && CaptureMode, ["signal"] = main && CaptureMode,
                    ["error"] = "", ["deviceName"] = (string?)_settings["captureName"] ?? "",
                    ["format"] = Format("NV12", 1920, 1080, 60), ["outputSubtype"] = "NV12", ["fps"] = main ? 60 : 0,
                    ["formats"] = formats.DeepClone(), ["selectedFormat"] = -1,
                },
                ["start"] = new JsonObject
                {
                    ["devices"] = _devicesScanned
                        ? new JsonArray(Device("Simulated USB3 HDMI Capture", "sim-capture-1"),
                                        Device("Simulated 4K60 Pro", "sim-capture-2"))
                        : new JsonArray(),
                    ["devicesScanned"] = _devicesScanned,
                    ["formatsLoaded"] = _devicesScanned,
                    ["formats"] = _devicesScanned ? formats.DeepClone() : new JsonArray(),
                    ["formatsError"] = "",
                    ["selectedFormat"] = -1,
                    ["defaultFormat"] = _devicesScanned ? "NV12 1920x1080 60 fps" : "",
                },
                ["audio"] = new JsonObject
                {
                    ["running"] = main, ["active"] = main, ["input"] = "Simulated capture audio",
                    ["output"] = "Speakers (simulated)", ["error"] = "", ["peak"] = main ? 0.3 + jitter() / 4 : 0,
                    ["latencyMs"] = 40, ["silentSec"] = 0, ["sampleRate"] = 48000, ["channels"] = 2,
                    ["inputs"] = new JsonArray(new JsonObject { ["name"] = "Simulated capture audio", ["id"] = "sim-audio" }),
                    ["inputName"] = "Simulated capture audio", ["note"] = "",
                },
                ["stats"] = new JsonObject
                {
                    ["kvmFps"] = main ? 60 + jitter() : 0, ["uniqueFps"] = game, ["decodeMs"] = main ? 1.1 + jitter() : 0,
                    ["srMs"] = sr ? 3.2 + jitter() : 0, ["decodedW"] = 1920, ["decodedH"] = 1080, ["outW"] = outW,
                    ["outH"] = outH, ["hwDecode"] = true,
                    ["decoderName"] = !main ? "" : CaptureMode ? "NV12 (GPU)" : Cuda ? "NVDEC" : "D3D11VA",
                    ["srState"] = !Bool("srEnabled") || !main ? "" : Cuda ? "Active" : "Needs an NVIDIA RTX GPU",
                    ["uniqueInterval"] = 1.0 / 30, ["kvmInterval"] = 1.0 / 60, ["lastDiff"] = 0.12,
                },
                ["present"] = new JsonObject
                {
                    ["outputFps"] = output, ["fgMs"] = fg ? (Cuda ? 4.8 : 1.9) + jitter() : 0,
                    ["addedLatencyMs"] = fg ? 1000.0 / 30 + ((int?)_settings["fgBufferMs"] ?? 4) : 0,
                    ["refreshHz"] = refresh, ["multiplier"] = fg ? 2 : 1, ["starvations"] = 0, ["extraBufferMs"] = 0,
                    ["fgState"] = !main || !Bool("fgEnabled") ? "" : fgAvailable ? "Active" : "Could not start frame generation",
                    ["fgName"] = fg ? (Cuda ? "NVIDIA VFG" : "AMD FRC") : "",
                },
            };
            return state.ToJsonString();
        }
    }

    private static JsonObject Format(string subtype, int w, int h, int fps) => new()
    {
        ["subtype"] = subtype, ["width"] = w, ["height"] = h, ["fpsNum"] = fps, ["fpsDen"] = 1, ["fps"] = fps,
        ["label"] = $"{subtype} {w}x{h} {fps} fps", ["native"] = true,
    };

    private static JsonObject Device(string name, string link) => new() { ["name"] = name, ["link"] = link };

    // Settings::ToJson defaults (src/settings.h).
    private static JsonObject DefaultSettings() => new()
    {
        ["mode"] = 0, ["captureLink"] = "", ["captureName"] = "", ["captureSubtype"] = "", ["captureW"] = 0,
        ["captureH"] = 0, ["captureFpsNum"] = 0, ["captureFpsDen"] = 1, ["captureRange"] = 0,
        ["captureAutoStart"] = true, ["audioEnabled"] = true, ["captureAudioId"] = "", ["audioVolume"] = 1.0,
        ["audioMuted"] = false, ["audioSync"] = true, ["audioOffsetMs"] = 0, ["host"] = "192.168.8.138",
        ["user"] = "admin", ["rememberPassword"] = false, ["password"] = "", ["certPin"] = "", ["autoConnect"] = true,
        ["quality"] = 5, ["zeroDelay"] = true, ["vencSmart"] = true, ["layout"] = 0, ["vsync"] = true,
        ["showStatusBar"] = true, ["showStatsOverlay"] = false, ["toolbarCollapsed"] = false, ["fgEnabled"] = false,
        ["fgTarget"] = 0, ["fgCustomFps"] = 120, ["fgQuality"] = 1, ["fgBufferMs"] = 4, ["fgAdaptiveBuffer"] = true,
        ["dupThreshold"] = 0.6, ["dupDetection"] = true, ["fgMaxGapMs"] = 120, ["srEnabled"] = false, ["srTarget"] = 0,
        ["srMode"] = 3, ["keyboardEnabled"] = true, ["mouseEnabled"] = true, ["scrollRate"] = 5,
        ["reverseScroll"] = false, ["relativeSense"] = 10, ["showCursor"] = true, ["gpuBackend"] = 0,
    };
}
