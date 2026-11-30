using System.Text.Json.Nodes;

namespace VidBox.UI.Native;

// Mirrors BuildState() in src/vidbox_api.cpp (camelCase JSON).

public sealed class EngineState
{
    public List<EngineEvent> Events { get; set; } = new();
    public string Screen { get; set; } = "login";  // login | connecting | main
    public JsonObject Settings { get; set; } = new();
    public bool PasswordSaved { get; set; }
    public bool CertPinned { get; set; }
    public string CertPinShort { get; set; } = "";
    public string LoginError { get; set; } = "";
    public bool CertMismatch { get; set; }
    public string FatalError { get; set; } = "";
    public string Toast { get; set; } = "";
    public string Gpu { get; set; } = "";
    public string GpuVendor { get; set; } = "";   // nvidia | amd | intel | other
    public string GpuBackend { get; set; } = "";  // cuda | d3d11 (src/gpu.h)
    public bool TearingSupported { get; set; }
    public bool VfxAvailable { get; set; }
    public string VfxSdkDir { get; set; } = "";
    public List<string> VsrModes { get; set; } = new();
    public FrameGenInfo FrameGen { get; set; } = new();
    public bool HasVideo { get; set; }
    public VideoMessageState VideoMessage { get; set; } = new();
    public KvmState Kvm { get; set; } = new();
    public CaptureState Capture { get; set; } = new();
    public StartState Start { get; set; } = new();
    public AudioState Audio { get; set; } = new();
    public StatsState Stats { get; set; } = new();
    public PresentState Present { get; set; } = new();
}

/// <summary>Which frame generator the engine's GPU path has: NVIDIA VFG (CUDA) or AMD FRC (D3D11).</summary>
public sealed class FrameGenInfo
{
    public string Provider { get; set; } = "";   // nvidia | amd | "" (no GPU)
    public bool Available { get; set; }
    public int FixedMultiplier { get; set; }     // 0: any rate (NVIDIA); 2: AMD FRC always doubles
    public string Status { get; set; } = "";
}

public sealed class EngineEvent
{
    public string Type { get; set; } = "";
}

public sealed class VideoMessageState
{
    public string Title { get; set; } = "";
    public List<string> Lines { get; set; } = new();
    public bool Retry { get; set; }
}

public sealed class KvmState
{
    public bool Running { get; set; }
    public bool EventsConnected { get; set; }
    public bool MediaConnected { get; set; }
    public string MediaError { get; set; } = "";
    public bool SourceOnline { get; set; }
    public int Width { get; set; }
    public int Height { get; set; }
    public int CapturedFps { get; set; }
    public int H264Bitrate { get; set; }
    public int H264Gop { get; set; }
    public bool MouseAbsolute { get; set; } = true;
    public bool HasRelativeMouse { get; set; }
    public bool MouseCaptured { get; set; }
    public bool CapsLock { get; set; }
    public bool KeyboardOnline { get; set; }
    public bool MouseOnline { get; set; }
    public bool AtxEnabled { get; set; }
    public bool AtxPowerLed { get; set; }
    public bool AtxHddLed { get; set; }
    public bool AudioConnected { get; set; }
    public string AudioState { get; set; } = "";
    public string AudioError { get; set; } = "";
}

public sealed class CaptureFormat
{
    public string Subtype { get; set; } = "";
    public int Width { get; set; }
    public int Height { get; set; }
    public uint FpsNum { get; set; }
    public uint FpsDen { get; set; } = 1;
    public double Fps { get; set; }
    public string Label { get; set; } = "";
    public bool Native { get; set; }
}

public sealed class CaptureState
{
    public bool Running { get; set; }
    public bool Opened { get; set; }
    public bool Signal { get; set; }
    public string Error { get; set; } = "";
    public string DeviceName { get; set; } = "";
    public CaptureFormat Format { get; set; } = new();
    public string OutputSubtype { get; set; } = "";
    public double Fps { get; set; }
    public List<CaptureFormat> Formats { get; set; } = new();
    public int SelectedFormat { get; set; } = -1;
}

public sealed class CaptureDevice
{
    public string Name { get; set; } = "";
    public string Link { get; set; } = "";
}

public sealed class StartState
{
    public List<CaptureDevice> Devices { get; set; } = new();
    public bool DevicesScanned { get; set; }
    public bool FormatsLoaded { get; set; }
    public List<CaptureFormat> Formats { get; set; } = new();
    public string FormatsError { get; set; } = "";
    public int SelectedFormat { get; set; } = -1;
    public string DefaultFormat { get; set; } = "";
}

public sealed class AudioDevice
{
    public string Name { get; set; } = "";
    public string Id { get; set; } = "";
}

public sealed class AudioState
{
    public bool Running { get; set; }
    public bool Active { get; set; }
    public string Input { get; set; } = "";
    public string Output { get; set; } = "";
    public string Error { get; set; } = "";
    public float Peak { get; set; }
    public double LatencyMs { get; set; }
    public double SilentSec { get; set; }
    public int SampleRate { get; set; }
    public int Channels { get; set; }
    public List<AudioDevice> Inputs { get; set; } = new();
    public string InputName { get; set; } = "";
    public string Note { get; set; } = "";
}

public sealed class StatsState
{
    public double KvmFps { get; set; }
    public double UniqueFps { get; set; }
    public double DecodeMs { get; set; }
    public double SrMs { get; set; }
    public int DecodedW { get; set; }
    public int DecodedH { get; set; }
    public int OutW { get; set; }
    public int OutH { get; set; }
    public bool HwDecode { get; set; }
    public string DecoderName { get; set; } = "";
    public string SrState { get; set; } = "";
    public double UniqueInterval { get; set; }
    public double KvmInterval { get; set; }
    public float LastDiff { get; set; }
}

public sealed class PresentState
{
    public double OutputFps { get; set; }
    public double FgMs { get; set; }
    public double AddedLatencyMs { get; set; }
    public double RefreshHz { get; set; } = 60;
    public int Multiplier { get; set; } = 1;
    public int Starvations { get; set; }
    public double ExtraBufferMs { get; set; }
    public string FgState { get; set; } = "";
    public string FgName { get; set; } = "";
}
