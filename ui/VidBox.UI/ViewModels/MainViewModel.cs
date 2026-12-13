using System.Runtime.CompilerServices;
using System.Text.Json.Nodes;
using Avalonia.Media;
using Avalonia.Threading;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Input;
using VidBox.UI.Native;
using VidBox.UI.Presence;

namespace VidBox.UI.ViewModels;

// Sidebar views (VS Code: view containers in the activity bar).
public enum PanelKind { None, Video, Audio, FrameGen, SuperRes, Input, Power, Settings }

/// <summary>
/// Everything the window shows. Polls the engine 20x per second and re-raises all properties; the engine's
/// settings are mirrored in <see cref="SettingsStore"/>, and writes go back as commands.
/// </summary>
public sealed partial class MainViewModel : ObservableObject
{
    private readonly Engine _engine;
    private readonly DispatcherTimer _timer;
    private readonly SettingsStore _s = new();
    private EngineState _st = new();
    private bool _refreshing;   // ignore control write-backs caused by our own refresh
    private bool _seeded;
    private readonly PresenceService _presence = new();

    public MainViewModel(Engine engine, string? startupWarning)
    {
        _engine = engine;
        StartupWarning = startupWarning ?? "";
        _timer = new DispatcherTimer(TimeSpan.FromMilliseconds(50), DispatcherPriority.Background, (_, _) => Refresh());
        Refresh();
        _timer.Start();
    }

    public Engine Engine => _engine;
    public EngineState St => _st;
    public string StartupWarning { get; }

    /// <summary>F11 pressed over the video (the engine window has the keyboard there).</summary>
    public event Action? ToggleFullscreenRequested;

    public void Shutdown()
    {
        _timer.Stop();
        _presence.Dispose();
        _engine.Stop();
    }

    private void Refresh()
    {
        EngineState? st = _engine.Poll();
        if (st is null) return;
        _refreshing = true;
        try
        {
            _st = st;
            _s.Update(st.Settings);
            if (!_seeded)
            {
                _host = _s.String("host");
                _user = _s.String("user");
                _remember = _s.Bool("rememberPassword");
                _seeded = true;
            }
            UpdateLists();
            _presence.StreamInfo = StreamSummary();
            if (!PanelAvailable(Panel)) Panel = PanelKind.None;
            OnPropertyChanged(string.Empty);
        }
        finally
        {
            _refreshing = false;
        }
        foreach (EngineEvent ev in st.Events)
            if (ev.Type == "toggleFullscreen") ToggleFullscreenRequested?.Invoke();
    }

    // ------------------------------------------------------------------ settings plumbing

    private void Set(string key, JsonNode? value)
    {
        if (_refreshing) return;
        _s.SetLocal(key, value?.DeepClone());
        _engine.SetSetting(key, value);
        OnPropertyChanged(string.Empty);
    }

    private bool B(string key) => _s.Bool(key);
    private int I(string key) => _s.Int(key);
    private double D(string key) => _s.Double(key);

    // ------------------------------------------------------------------ screens

    public bool IsLogin => _st.Screen != "main";
    public bool IsConnecting => _st.Screen == "connecting";
    public bool IsMain => _st.Screen == "main";
    public bool CanEditLogin => !IsConnecting;

    [ObservableProperty] private bool _isFullscreen;
    public bool ShowChrome => !IsFullscreen;
    public bool ShowStatusBar => !IsFullscreen && B("showStatusBar");
    partial void OnIsFullscreenChanged(bool value) => OnPropertyChanged(string.Empty);

    // ------------------------------------------------------------------ start screen

    public int ModeIndex
    {
        get => I("mode");
        set { if (value is 0 or 1 && value != ModeIndex) Set("mode", value); }
    }
    public bool IsCaptureMode => I("mode") == 1;
    public bool IsKvmMode => !IsCaptureMode;
    public string StartTitle => IsCaptureMode ? "Capture card" : "GLKVM";
    public string StartSubtitle => IsCaptureMode ? "Local HDMI capture card" : "GL.iNet GLKVM over the network";

    private string _host = "", _user = "", _password = "";
    private bool _remember;
    public string Host { get => _host; set => SetProperty(ref _host, value); }
    public string User { get => _user; set => SetProperty(ref _user, value); }
    public string Password { get => _password; set => SetProperty(ref _password, value); }
    public bool Remember { get => _remember; set => SetProperty(ref _remember, value); }

    public string LoginButtonText => IsConnecting ? "Connecting..." : "Log in";
    public bool PasswordSaved => _st.PasswordSaved;
    public string LoginError => _st.LoginError;
    public bool HasLoginError => _st.LoginError.Length > 0;
    public bool CertMismatch => _st.CertMismatch;
    public string FatalError => _st.FatalError.Length > 0 ? _st.FatalError : StartupWarning;
    public bool HasFatalError => FatalError.Length > 0;

    [RelayCommand]
    private void Login()
    {
        if (IsConnecting) return;
        _engine.Send("login", new { host = Host.Trim(), user = User.Trim(), password = Password, remember = Remember });
        Password = "";
    }

    [RelayCommand]
    private void LoginSaved() => _engine.Send("loginSaved", new { host = Host.Trim(), user = User.Trim() });

    [RelayCommand]
    private void TrustNewCert() => _engine.Send("trustNewCert");

    public bool CaptureAutoStart { get => B("captureAutoStart"); set => Set("captureAutoStart", value); }
    public bool AutoConnect { get => B("autoConnect"); set => Set("autoConnect", value); }

    // capture card pickers
    public List<string> DeviceNames { get; private set; } = new();
    public bool HasDevices => _st.Start.Devices.Count > 0;
    public string DevicePlaceholder => _st.Start.DevicesScanned && !HasDevices ? "No video capture devices found" : "Select...";
    public int DeviceIndex
    {
        get => _st.Start.Devices.FindIndex(d => d.Link == _s.String("captureLink"));
        set
        {
            if (_refreshing || value < 0 || value >= _st.Start.Devices.Count) return;
            CaptureDevice d = _st.Start.Devices[value];
            if (d.Link == _s.String("captureLink")) return;
            _s.SetLocal("captureLink", d.Link);
            _s.SetLocal("captureSubtype", "");
            _engine.Send("selectDevice", new { link = d.Link });
            OnPropertyChanged(string.Empty);
        }
    }

    [RelayCommand]
    private void RefreshDevices() => _engine.Send("refreshDevices");

    public List<string> StartFormatLabels { get; private set; } = new();
    public bool StartFormatsLoaded => _st.Start.FormatsLoaded;
    public int StartFormatIndex
    {
        get => _st.Start.FormatsLoaded ? SavedFormatIndex(_st.Start.Formats) + 1 : 0;
        set => PickFormat(_st.Start.Formats, value, restart: false);
    }
    public string StartFormatsError => _st.Start.FormatsError;
    public bool CanStartCapture => _s.String("captureLink").Length > 0 && !IsConnecting;

    [RelayCommand]
    private void StartCapture() => _engine.Send("startCapture");

    private int SavedFormatIndex(List<CaptureFormat> formats)
    {
        string sub = _s.String("captureSubtype");
        if (sub.Length == 0) return -1;
        int w = I("captureW"), h = I("captureH"), n = I("captureFpsNum"), d = I("captureFpsDen");
        return formats.FindIndex(f => f.Subtype == sub && f.Width == w && f.Height == h && f.FpsNum == n && f.FpsDen == d);
    }

    // index 0 = Automatic, then the formats
    private void PickFormat(List<CaptureFormat> formats, int index, bool restart)
    {
        if (_refreshing || index < 0 || index > formats.Count || index == SavedFormatIndex(formats) + 1) return;
        if (index == 0)
        {
            _s.SetLocal("captureSubtype", "");
            _engine.Send("setCaptureFormat", new { auto = true, restart });
        }
        else
        {
            CaptureFormat f = formats[index - 1];
            _s.SetLocal("captureSubtype", f.Subtype);
            _s.SetLocal("captureW", f.Width);
            _s.SetLocal("captureH", f.Height);
            _s.SetLocal("captureFpsNum", f.FpsNum);
            _s.SetLocal("captureFpsDen", f.FpsDen);
            _engine.Send("setCaptureFormat", new
            {
                subtype = f.Subtype, width = f.Width, height = f.Height, fpsNum = f.FpsNum, fpsDen = f.FpsDen, restart,
            });
        }
        OnPropertyChanged(string.Empty);
    }

    // ------------------------------------------------------------------ lists (replaced only when their content changes)

    public List<string> CaptureFormatLabels { get; private set; } = new();
    public List<string> AudioInputLabels { get; private set; } = new();
    public List<string> VsrModes { get; private set; } = new();
    public List<string> FgTargetLabels { get; private set; } = new();

    private static void Replace(List<string> current, List<string> next, Action<List<string>> assign)
    {
        if (!current.SequenceEqual(next)) assign(next);
    }

    private void UpdateLists()
    {
        Replace(DeviceNames, _st.Start.Devices.Select(d => d.Name).ToList(), l => DeviceNames = l);

        var start = new List<string>();
        if (_st.Start.FormatsLoaded)
        {
            start.Add(_st.Start.DefaultFormat.Length > 0 ? $"Automatic  ({_st.Start.DefaultFormat})" : "Automatic");
            start.AddRange(_st.Start.Formats.Select(f => f.Label));
        }
        else
        {
            start.Add(_s.String("captureLink").Length > 0 ? "Reading formats..." : "-");
        }
        Replace(StartFormatLabels, start, l => StartFormatLabels = l);

        var running = new List<string>
        {
            _st.Capture.Format.Width > 0 ? $"Automatic  ({_st.Capture.Format.Label})" : "Automatic",
        };
        running.AddRange(_st.Capture.Formats.Select(f => f.Label));
        Replace(CaptureFormatLabels, running, l => CaptureFormatLabels = l);

        var inputs = new List<string>
        {
            _st.Audio.InputName.Length > 0 && _s.String("captureAudioId").Length == 0
                ? $"Automatic  ({_st.Audio.InputName})"
                : "Automatic",
        };
        inputs.AddRange(_st.Audio.Inputs.Select(d => d.Name));
        Replace(AudioInputLabels, inputs, l => AudioInputLabels = l);

        Replace(VsrModes, _st.VsrModes, l => VsrModes = l);

        double hz = Math.Round(_st.Present.RefreshHz);
        Replace(FgTargetLabels, [$"Match display ({hz:0} Hz)", "2x game fps", "3x game fps", "4x game fps", "Custom"],
                l => FgTargetLabels = l);
    }

    // ------------------------------------------------------------------ toolbar and panels

    private PanelKind _panel;
    public PanelKind Panel
    {
        get => _panel;
        set
        {
            if (!SetProperty(ref _panel, value)) return;
            if (value != PanelKind.None) _lastPanel = value;
            OnPropertyChanged(string.Empty);
        }
    }

    public bool PaneOpen => Panel != PanelKind.None && !IsFullscreen && IsMain;
    public bool ShowActivityBar => IsMain && !IsFullscreen;

    private PanelKind _lastPanel = PanelKind.Video;

    /// <summary>Ctrl+B: hide the sidebar, or bring back the last view.</summary>
    [RelayCommand]
    private void ToggleSidebar()
    {
        if (Panel != PanelKind.None) { _lastPanel = Panel; Panel = PanelKind.None; }
        else Panel = _lastPanel;
    }

    /// <summary>Opens a sidebar view by name (status bar items).</summary>
    [RelayCommand]
    private void ShowView(string name)
    {
        if (Enum.TryParse(name, out PanelKind p) && PanelAvailable(p)) Panel = p;
    }

    // ------------------------------------------------------------------ bottom panel (performance)

    [ObservableProperty] private bool _perfOpen;
    partial void OnPerfOpenChanged(bool value) => OnPropertyChanged(string.Empty);
    public bool ShowPerf => PerfOpen && IsMain && !IsFullscreen;

    [RelayCommand]
    private void TogglePerf() => PerfOpen = !PerfOpen;

    public sealed record Stat(string Label, string Value, string Detail);

    public List<Stat> PerfStats
    {
        get
        {
            StatsState s = _st.Stats;
            PresentState p = _st.Present;
            var list = new List<Stat>
            {
                new(IsCaptureMode ? "CAPTURE" : "KVM STREAM", $"{s.KvmFps:0.0} fps", $"{s.KvmInterval * 1000:0.0} ms"),
                new("GAME FRAMES", $"{s.UniqueFps:0.0} fps", $"{s.UniqueInterval * 1000:0.0} ms"),
                new("OUTPUT", $"{p.OutputFps:0.0} fps", $"@ {p.RefreshHz:0} Hz"),
                new("DECODE", $"{s.DecodeMs:0.00} ms", s.DecoderName),
            };
            if (B("srEnabled")) list.Add(new("UPSCALE", $"{s.SrMs:0.00} ms", $"{s.OutW}x{s.OutH}"));
            if (B("nrEnabled")) list.Add(new("NEURAL RENDER", $"{s.NrMs:0.00} ms", s.NrState == "Active" ? "DLSS NR" : s.NrState));
            if (B("fgEnabled"))
            {
                list.Add(new("FRAME GEN", $"{p.FgMs:0.00} ms", $"x{p.Multiplier}"));
                list.Add(new("ADDED DELAY", $"{p.AddedLatencyMs:0.0} ms", p.ExtraBufferMs > 0 ? $"buffer +{p.ExtraBufferMs:0} ms" : ""));
                list.Add(new("LATE FRAMES", $"{p.Starvations}", ""));
            }
            list.Add(new("FRAME DIFF", $"{s.LastDiff:0.00}", "repeat threshold " + D("dupThreshold").ToString("0.00")));
            return list;
        }
    }

    private bool PanelAvailable(PanelKind p) => p switch
    {
        PanelKind.Input => IsMain && !IsCaptureMode,
        PanelKind.Power => IsMain && !IsCaptureMode && _st.Kvm.AtxEnabled,
        PanelKind.None => true,
        _ => IsMain,
    };

    private bool IsPanel(PanelKind p) => Panel == p;
    private void TogglePanel(PanelKind p, bool on)
    {
        if (on) Panel = p;
        else if (Panel == p) Panel = PanelKind.None;
    }

    public bool PanelVideo { get => IsPanel(PanelKind.Video); set => TogglePanel(PanelKind.Video, value); }
    public bool PanelAudio { get => IsPanel(PanelKind.Audio); set => TogglePanel(PanelKind.Audio, value); }
    public bool PanelFrameGen { get => IsPanel(PanelKind.FrameGen); set => TogglePanel(PanelKind.FrameGen, value); }
    public bool PanelSuperRes { get => IsPanel(PanelKind.SuperRes); set => TogglePanel(PanelKind.SuperRes, value); }
    public bool PanelInput { get => IsPanel(PanelKind.Input); set => TogglePanel(PanelKind.Input, value); }
    public bool PanelPower { get => IsPanel(PanelKind.Power); set => TogglePanel(PanelKind.Power, value); }
    public bool PanelSettings { get => IsPanel(PanelKind.Settings); set => TogglePanel(PanelKind.Settings, value); }

    public bool ShowKvmTools => !IsCaptureMode;
    public bool ShowPowerTool => !IsCaptureMode && _st.Kvm.AtxEnabled;

    public string PanelTitle => Panel switch
    {
        PanelKind.Video => "VIDEO",
        PanelKind.Audio => "AUDIO",
        PanelKind.FrameGen => "FRAME GENERATION",
        PanelKind.SuperRes => "SUPER RESOLUTION",
        PanelKind.Input => "INPUT",
        PanelKind.Power => "POWER",
        PanelKind.Settings => "SETTINGS",
        _ => "",
    };

    [RelayCommand]
    private void ClosePanel() => Panel = PanelKind.None;

    // "on" indicators for the toolbar
    public bool FrameGenOn => B("fgEnabled");
    public bool SuperResOn => B("srEnabled") || B("nrEnabled");
    public bool AudioOn => _st.Audio.Active && !B("audioMuted") && (IsCaptureMode || _st.Kvm.AudioConnected);
    public string AudioIcon => B("audioMuted") ? "" : "";
    public string FullscreenIcon => IsFullscreen ? "" : "";

    [RelayCommand]
    private void ToggleFullscreen() => ToggleFullscreenRequested?.Invoke();

    // ------------------------------------------------------------------ video area

    public string VideoMessageTitle => _st.VideoMessage.Title;
    public string VideoMessageBody => string.Join("\n", _st.VideoMessage.Lines.Select(l => "•  " + l));
    public bool HasVideoMessageBody => _st.VideoMessage.Lines.Count > 0;
    public bool VideoMessageRetry => _st.VideoMessage.Retry;
    // The video is a separate native window, so it's hidden (not overlaid) while there's a message to show.
    public bool ShowVideo => IsMain && _st.HasVideo && _st.VideoMessage.Title.Length == 0;
    public bool ShowVideoMessage => IsMain && !ShowVideo && _st.VideoMessage.Title.Length > 0;

    [RelayCommand]
    private void ChooseAnotherDevice() => _engine.Send("logout");

    // Notifications (VS Code: bottom right, one at a time). The engine's toasts are informational and expire by
    // themselves; the close button hides the current one.
    private string _dismissedToast = "";
    public string Toast => _st.Toast;
    public bool HasToast => IsMain && _st.Toast.Length > 0 && _st.Toast != _dismissedToast;

    [RelayCommand]
    private void DismissToast()
    {
        _dismissedToast = _st.Toast;
        OnPropertyChanged(string.Empty);
    }

    // ------------------------------------------------------------------ status bar

    public IBrush StatusBrush
    {
        get
        {
            if (IsCaptureMode)
            {
                CaptureState c = _st.Capture;
                return c.Error.Length > 0 ? ErrorBrush : c.Opened && c.Signal ? SuccessBrush : WarningBrush;
            }
            KvmState k = _st.Kvm;
            return k.EventsConnected && k.MediaConnected ? (k.SourceOnline ? SuccessBrush : WarningBrush) : ErrorBrush;
        }
    }

    // From the theme (App.axaml).
    private static IBrush ThemeBrush(string key) =>
        Avalonia.Application.Current?.TryGetResource(key, null, out object? v) == true && v is IBrush b ? b : Brushes.Gray;
    private static readonly IBrush SuccessBrush = ThemeBrush("VbSuccess");
    private static readonly IBrush WarningBrush = ThemeBrush("VbWarning");
    private static readonly IBrush ErrorBrush = ThemeBrush("VbError");

    public string StatusText
    {
        get
        {
            if (IsCaptureMode)
            {
                CaptureState c = _st.Capture;
                return c.Error.Length > 0 ? "Error" : !c.Opened ? "Opening" : c.Signal ? "Capturing" : "No signal";
            }
            KvmState k = _st.Kvm;
            return k.EventsConnected && k.MediaConnected ? (k.SourceOnline ? "Connected" : "No signal") : "Connecting";
        }
    }

    public string StatusSource
    {
        get
        {
            if (IsCaptureMode)
            {
                CaptureFormat f = _st.Capture.Format;
                string fmt = f.Width > 0 ? $"   {f.Width}x{f.Height} {f.Subtype}" : "";
                return $"{_s.String("captureName")}{fmt}   Capture {_st.Stats.KvmFps:0} fps";
            }
            string res = _st.Kvm.Width > 0 ? $"   {_st.Kvm.Width}x{_st.Kvm.Height}" : "";
            return $"{_s.String("host")}{res}   KVM {_st.Stats.KvmFps:0} fps";
        }
    }

    public string StatusRates
    {
        get
        {
            string s = $"Game {_st.Stats.UniqueFps:0} fps   Output {_st.Present.OutputFps:0} fps";
            if (B("fgEnabled")) s += $"   FG +{_st.Present.AddedLatencyMs:0} ms";
            if (B("srEnabled") && _st.Stats.SrState == "Active") s += $"   VSR {_st.Stats.OutH}p";
            if (B("nrEnabled") && _st.Stats.NrState == "Active") s += "   DLSS NR";
            return s;
        }
    }

    // left: the source and its connection state (workspace level); right: what the pipeline is doing
    public string SourceIndicator => IsCaptureMode ? "Capture card" : "GLKVM";
    public bool StatusProblem => IsCaptureMode ? _st.Capture.Error.Length > 0
                                               : !(_st.Kvm.EventsConnected && _st.Kvm.MediaConnected) && _st.Kvm.MediaError.Length > 0;
    public string StatusGlyph => StatusProblem ? "\uE783"
        : StatusText is "Connected" or "Capturing" ? "\uE73E"
        : StatusText == "No signal" ? "\uE7BA" : "\uE895";
    public string StatusGame => $"Game {_st.Stats.UniqueFps:0} fps";
    public string StatusOutput => $"Output {_st.Present.OutputFps:0} fps";
    public bool StatusFgVisible => B("fgEnabled");
    public string StatusFg => $"FG +{_st.Present.AddedLatencyMs:0} ms";
    public bool StatusVsrVisible => B("srEnabled") && _st.Stats.SrState == "Active";
    public string StatusVsr => $"VSR {_st.Stats.OutH}p";
    public bool StatusNrVisible => B("nrEnabled") && _st.Stats.NrState == "Active";
    public string StatusNr => "DLSS NR";
    public string StatusDecoder => _st.Stats.DecoderName.Length > 0 ? _st.Stats.DecoderName : "-";
    public string StatusGpu => _st.Gpu;

    public string StatusHardware => $"{(_st.Stats.DecoderName.Length > 0 ? _st.Stats.DecoderName : "-")}   {_st.Gpu}";

    // ------------------------------------------------------------------ Video panel

    private static readonly int[] QualityValues = [5, 0, 1, 2, 3, 4];  // Auto, Low, Medium, High, Ultra, Lossless
    public int QualityIndex
    {
        get => Math.Max(0, Array.IndexOf(QualityValues, I("quality")));
        set { if (value >= 0 && value < QualityValues.Length) Set("quality", QualityValues[value]); }
    }
    public int ResponseIndex { get => B("zeroDelay") ? 0 : 1; set { if (value >= 0) Set("zeroDelay", value == 0); } }
    public int EncoderIndex { get => B("vencSmart") ? 0 : 1; set { if (value >= 0) Set("vencSmart", value == 0); } }
    public int LayoutIndex { get => I("layout"); set { if (value >= 0) Set("layout", value); } }

    [ObservableProperty] private int _customBitrate = 5000;
    [ObservableProperty] private int _customGop = 60;

    [RelayCommand]
    private void ApplyBitrate() => _engine.Send("customBitrate", new { bitrate = CustomBitrate, gop = CustomGop });

    public string CurrentBitrate => _st.Kvm.H264Bitrate > 0 || _st.Kvm.H264Gop > 0
        ? $"Current: {_st.Kvm.H264Bitrate} kbps, GOP {_st.Kvm.H264Gop}"
        : "";

    [RelayCommand]
    private void RequestKeyframe() => _engine.Send("requestKeyframe");

    // capture card
    public string CaptureDeviceName => _s.String("captureName") is { Length: > 0 } n ? n : "Capture card";
    public int CaptureFormatIndex
    {
        get => SavedFormatIndex(_st.Capture.Formats) + 1;
        set => PickFormat(_st.Capture.Formats, value, restart: true);
    }
    public bool CaptureFormatsAvailable => _st.Capture.Formats.Count > 0;
    public string CaptureReceiving
    {
        get
        {
            CaptureState c = _st.Capture;
            if (!c.Opened) return "";
            string s = $"Receiving {c.Fps:0} fps";
            if (c.Format.Width > 0 && !c.Format.Native) s += $"\nWindows converts {c.Format.Subtype} to {c.OutputSubtype}";
            return s;
        }
    }
    public bool CaptureIsMjpeg => _st.Capture.Opened && _st.Capture.Format.Subtype == "MJPG";
    public int ColorRangeIndex { get => I("captureRange"); set { if (value >= 0) Set("captureRange", value); } }

    // ------------------------------------------------------------------ Audio panel

    public bool AudioEnabled { get => B("audioEnabled"); set => Set("audioEnabled", value); }
    public string AudioToggleLabel => IsCaptureMode ? "Play the capture card's audio" : "Play the console's audio from the KVM";
    public double AudioVolume { get => Math.Round(D("audioVolume") * 100); set => Set("audioVolume", Math.Clamp(value, 0, 100) / 100.0); }
    public bool AudioMuted { get => B("audioMuted"); set => Set("audioMuted", value); }
    public bool AudioSync { get => B("audioSync"); set => Set("audioSync", value); }
    public double AudioOffsetMs { get => I("audioOffsetMs"); set => Set("audioOffsetMs", (int)Math.Round(value)); }

    /// <summary>Input level 0..1 on a dB scale (-60..0 dB), so quiet game audio still moves the bar.</summary>
    public double AudioLevel
    {
        get
        {
            if (!_st.Audio.Active || _st.Audio.Peak <= 0) return 0;
            double db = 20 * Math.Log10(_st.Audio.Peak);
            return Math.Clamp((db + 60) / 60, 0, 1);
        }
    }

    public int AudioInputIndex
    {
        get
        {
            string id = _s.String("captureAudioId");
            return id.Length == 0 ? 0 : _st.Audio.Inputs.FindIndex(d => d.Id == id) + 1;
        }
        set
        {
            if (_refreshing || value < 0 || value > _st.Audio.Inputs.Count) return;
            Set("captureAudioId", value == 0 ? "" : _st.Audio.Inputs[value - 1].Id);
        }
    }

    [RelayCommand]
    private void RefreshAudio() => _engine.Send("refreshAudio");

    public string AudioStatus => AudioStatusInfo().text;
    public string AudioStatusDetail => AudioStatusInfo().detail;
    public bool AudioStatusOk => AudioStatusInfo().kind == 1;
    public bool AudioStatusWarn => AudioStatusInfo().kind == 2;
    public bool AudioSilentWarning => IsCaptureMode && B("audioEnabled") && _st.Audio.Active && _st.Audio.SilentSec > 3.0;
    public bool AudioSilentNoSignal => !_st.Capture.Signal;

    // kind: 0 dim, 1 success, 2 warning
    private (string text, string detail, int kind) AudioStatusInfo()
    {
        AudioState a = _st.Audio;
        if (!B("audioEnabled")) return ("Audio is off", "", 0);
        if (IsCaptureMode && a.Note.Length > 0) return (a.Note, "", 2);
        if (!IsCaptureMode)
        {
            if (a.Error.Length > 0) return (a.Error, "", 2);
            KvmState k = _st.Kvm;
            if (!k.AudioConnected)
                return k.AudioError.Length > 0
                    ? (k.AudioError, "Retrying automatically.", 2)
                    : ($"Connecting to the KVM's audio ({(k.AudioState.Length > 0 ? k.AudioState : "starting")})...", "", 0);
            if (a.Active) return ($"Playing on {a.Output}", $"Opus over WebRTC, {a.SampleRate} Hz, {a.LatencyMs:0} ms buffered", 1);
            return ("Starting audio...", "", 0);
        }
        if (a.Error.Length > 0) return (a.Error, "", 2);
        if (a.Active) return ($"Playing on {a.Output}", $"{a.SampleRate} Hz, {a.Channels} ch, {a.LatencyMs:0} ms buffered", 1);
        return ("Starting audio...", "", 0);
    }

    // ------------------------------------------------------------------ Frame generation panel

    public bool VfxAvailable => _st.VfxAvailable;
    // Fixed-step frame generation (AMD FRC: the midpoint only) sets the output rate itself.
    public bool FgFixedRate => _st.FgFixedSteps > 0;
    public bool FgTargetSelectable => !FgFixedRate;
    public string FgFixedRateText =>
        $"AMD FRC generates one frame between each pair of real ones, so the output is {_st.FgFixedSteps}x the game's frame rate.";
    public bool FgEnabled { get => B("fgEnabled"); set => Set("fgEnabled", value); }
    public int FgTargetIndex { get => I("fgTarget"); set { if (value >= 0) Set("fgTarget", value); } }
    public bool FgCustom => I("fgTarget") == 4;
    public bool FgCustomVisible => FgCustom && FgTargetSelectable;
    public double FgCustomFps { get => I("fgCustomFps"); set => Set("fgCustomFps", (int)Math.Round(value)); }
    public int FgQualityIndex { get => I("fgQuality"); set { if (value >= 0) Set("fgQuality", value); } }
    public double FgBufferMs { get => I("fgBufferMs"); set => Set("fgBufferMs", (int)Math.Round(value)); }
    public bool FgAdaptiveBuffer { get => B("fgAdaptiveBuffer"); set => Set("fgAdaptiveBuffer", value); }
    public bool DupDetection { get => B("dupDetection"); set => Set("dupDetection", value); }
    public double DupThreshold { get => Math.Round(D("dupThreshold"), 2); set => Set("dupThreshold", Math.Round(value, 2)); }
    public double FgMaxGapMs { get => I("fgMaxGapMs"); set => Set("fgMaxGapMs", (int)Math.Round(value)); }

    public string FgState => _st.Present.FgState.Length > 0 ? _st.Present.FgState : "Waiting for video";
    public bool FgStateOk => _st.Present.FgState == "Active";
    public bool FgStateError => _st.Present.FgState.StartsWith("Could not", StringComparison.Ordinal);
    public bool FgStateWarn => !FgStateOk && !FgStateError;
    public string FgRates => $"Game: {_st.Stats.UniqueFps:0} fps    Output: {_st.Present.OutputFps:0} fps";
    public string FgTimings => $"Generation: {_st.Present.FgMs:0.0} ms    Added latency: ~{_st.Present.AddedLatencyMs:0} ms";
    public string FgLateFrames => _st.Present.Starvations > 0
        ? $"Late frames: {_st.Present.Starvations} (buffer +{_st.Present.ExtraBufferMs:0} ms)"
        : "";
    public bool FgTooSlow => B("fgEnabled") && _st.Present.FgMs > 0.8 * 1000.0 / Math.Max(1.0, _st.Present.RefreshHz);
    public string FgTooSlowText => IsAmd
        ? $"Generation takes longer than one refresh at {_st.Present.RefreshHz:0} Hz. Use Performance."
        : $"Generation takes longer than one refresh at {_st.Present.RefreshHz:0} Hz. Use Balanced, or a 2x/3x target.";
    public string LastDiff => $"Last frame difference: {_st.Stats.LastDiff:0.00}";

    // ------------------------------------------------------------------ Super resolution panel

    public bool SrEnabled { get => B("srEnabled"); set => Set("srEnabled", value); }
    public int SrTargetIndex { get => I("srTarget") == 0 ? 0 : 1; set { if (value >= 0) Set("srTarget", value); } }
    public int SrModeIndex { get => I("srMode"); set { if (value >= 0) Set("srMode", value); } }
    public string SrHint => IsApple
        ? "AI upscaling of the picture (VideoToolbox super resolution, macOS 26 or later)."
        : IsCaptureMode
            ? "AI upscaling for the capture card's picture (RTX Video Super Resolution)."
            : "AI upscaling and compression clean-up for the KVM's H.264 stream (RTX Video Super Resolution).";

    // Frame generation and super resolution come from NVIDIA's Video Effects SDK (Windows CUDA path, Linux), AMD FRC
    // (frame generation only, Windows D3D12 path) or VideoToolbox (macOS).
    private bool IsApple => _st.Platform == "macos";
    private bool IsAmd => _st.GpuBackend == "d3d12";
    public string FgHeader => IsApple ? "FRAME GENERATION" : IsAmd ? "AMD FRAME GENERATION" : "NVIDIA VIDEO FRAME GENERATION";
    public string SrHeader => IsApple ? "SUPER RESOLUTION" : "NVIDIA VIDEO SUPER RESOLUTION";
    public string VfxMissingText => _st.Platform switch
    {
        "macos" => "Frame generation needs macOS 15.4 or later.",
        "linux" => "This build has no NVIDIA Video Effects SDK for Linux, so frame generation and super resolution are off.",
        _ when IsAmd => $"{_st.VfxStatus}. AMD frame generation uses AMF's FRC, which comes with the AMD Radeon driver.",
        _ => "NVIDIA Video Effects SDK not found. Frame generation needs the SDK with the nvvfxvideoframegeneration feature installed.",
    };
    public string FgHint => IsApple
        ? "Generates new frames between the console's real ones (VideoToolbox). A 30 fps game is shown at your display's refresh rate."
        : IsAmd
            ? "Generates a frame between each pair of the console's real ones with AMD FRC (part of the Radeon driver). A 30 fps game is shown at 60 fps."
            : "Generates new frames between the console's real ones on your RTX GPU. A 30 fps game is shown at your monitor's refresh rate.";
    public bool SrAvailable => _st.SrAvailable;
    public string SrUnavailableText => _st.Platform switch
    {
        "macos" => "Super resolution needs macOS 26 or later.",
        "linux" => "This build has no NVIDIA Video Effects SDK for Linux, so super resolution is off.",
        _ when IsAmd => "Super resolution is NVIDIA RTX Video Super Resolution, which needs an NVIDIA RTX GPU on the CUDA path.",
        _ => "NVIDIA Video Effects SDK not found. Super resolution needs the SDK with the nvvfxvideosuperres feature installed.",
    };
    public string SrModeHint => IsCaptureMode
        ? "Uncompressed capture is clean, so the plain modes fit best; \"Streaming artifacts\" modes help with MJPEG. Upscaled frames also feed frame generation, which costs more at 4K."
        : "\"Streaming artifacts\" modes are tuned for compressed video like the KVM's. Upscaled frames also feed frame generation, which costs more at 4K.";
    public string SrState => _st.Stats.SrState.Length > 0 ? _st.Stats.SrState : "Waiting for video";
    public bool SrStateOk => _st.Stats.SrState == "Active";
    public string SrSizes => $"{_st.Stats.DecodedW}x{_st.Stats.DecodedH}  →  {_st.Stats.OutW}x{_st.Stats.OutH}";
    public string SrTime => $"Upscale time: {_st.Stats.SrMs:0.0} ms";

    // ------------------------------------------------------------------ DLSS Neural Rendering (super resolution panel)

    // Style values in list order (the runtime's numbering: 0 default, 1 natural, 2 cinematic, 3+ experimental).
    private static readonly int[] NrStyleValues = [1, 2, 0, 3, 4, 5, 6];
    public List<string> NrStyles { get; } = ["Natural", "Cinematic", "Default", "Experimental 3", "Experimental 4",
                                             "Experimental 5", "Experimental 6"];
    public bool NrShown => _st.NrCompiledIn;
    public bool NrCanEnable => _st.NrAvailable && _st.NrRuntimePresent;
    public bool NrRuntimeMissing => _st.NrCompiledIn && !_st.NrRuntimePresent;
    public string NrRuntimeMissingText =>
        $"VidBox doesn't include NVIDIA's Neural Rendering runtime. Put your own nvngx_dlssnr.dll in {_st.NrRuntimeDir}, then restart VidBox.";
    public bool NrEnabled { get => B("nrEnabled"); set => Set("nrEnabled", value); }
    public int NrStyleIndex
    {
        get => Math.Max(0, Array.IndexOf(NrStyleValues, I("nrStyle")));
        set { if (value >= 0 && value < NrStyleValues.Length) Set("nrStyle", NrStyleValues[value]); }
    }
    public int NrPresetIndex { get => Math.Clamp(I("nrPreset"), 0, 3); set { if (value >= 0) Set("nrPreset", value); } }
    public double NrIntensity { get => Math.Round(D("nrIntensity"), 2); set => Set("nrIntensity", Math.Round(value, 2)); }
    public double NrTone { get => Math.Round(D("nrTone"), 2); set => Set("nrTone", Math.Round(value, 2)); }
    public double NrStructure { get => Math.Round(D("nrStructure"), 2); set => Set("nrStructure", Math.Round(value, 2)); }
    public bool NrSkinCustom { get => D("nrSkin") >= 0; set => Set("nrSkin", value ? 1.0 : -1.0); }
    public double NrSkin { get => Math.Round(Math.Max(0, D("nrSkin")), 2); set => Set("nrSkin", Math.Round(value, 2)); }
    public bool NrAutoMask { get => B("nrAutoMask"); set => Set("nrAutoMask", value); }
    public string NrState => _st.Stats.NrState.Length > 0 ? _st.Stats.NrState : "Waiting for video";
    public bool NrStateOk => _st.Stats.NrState == "Active";
    public string NrTime => $"Neural rendering time: {_st.Stats.NrMs:0.0} ms";

    // ------------------------------------------------------------------ Keyboard panel

    public bool KeyboardEnabled { get => B("keyboardEnabled"); set => Set("keyboardEnabled", value); }
    public bool CapsLock => _st.Kvm.CapsLock;
    [ObservableProperty] private string _pasteText = "";

    /// <summary>Parameter: key codes joined with '+', e.g. "ControlLeft+AltLeft+Delete".</summary>
    [RelayCommand]
    private void SendKeys(string combo) => _engine.Send("keys", new { keys = combo.Split('+') });

    [RelayCommand]
    private void Paste()
    {
        if (PasteText.Length > 0) _engine.Send("paste", new { text = PasteText });
    }

    // ------------------------------------------------------------------ Mouse panel

    public bool MouseEnabled { get => B("mouseEnabled"); set => Set("mouseEnabled", value); }
    public bool HasRelativeMouse => _st.Kvm.HasRelativeMouse;
    public int MouseModeIndex
    {
        get => _st.Kvm.MouseAbsolute ? 0 : 1;
        set
        {
            if (_refreshing || value < 0 || value == MouseModeIndex) return;
            _engine.Send("mouseOutput", new { output = value == 0 ? "usb" : "usb_rel" });
        }
    }
    public string MouseModeHint => _st.Kvm.MouseAbsolute
        ? "The pointer follows your cursor over the video."
        : "Click the video to capture the mouse. Press Ctrl+Alt to release it.";
    public bool ShowCursor { get => B("showCursor"); set => Set("showCursor", value); }
    public double RelativeSense { get => I("relativeSense"); set => Set("relativeSense", (int)Math.Round(value)); }
    public double ScrollRate { get => I("scrollRate"); set => Set("scrollRate", (int)Math.Round(value)); }
    public bool ReverseScroll { get => B("reverseScroll"); set => Set("reverseScroll", value); }

    // ------------------------------------------------------------------ Power panel

    public bool PowerLed => _st.Kvm.AtxPowerLed;
    public bool HddLed => _st.Kvm.AtxHddLed;
    public string PowerText => _st.Kvm.AtxPowerLed ? "Power on" : "Power off";

    [ObservableProperty] private string _pendingAtx = "";
    public bool HasPendingAtx => PendingAtx.Length > 0;
    public string PendingAtxText => PendingAtx switch
    {
        "power" => "Press the power button?",
        "power_long" => "Hold the power button (force off)?",
        "reset" => "Press reset?",
        _ => "",
    };
    partial void OnPendingAtxChanged(string value) => OnPropertyChanged(string.Empty);

    [RelayCommand]
    private void AskAtx(string button) => PendingAtx = button;

    [RelayCommand]
    private void ConfirmAtx()
    {
        if (PendingAtx.Length > 0) _engine.Send("atx", new { button = PendingAtx });
        PendingAtx = "";
    }

    [RelayCommand]
    private void CancelAtx() => PendingAtx = "";

    // ------------------------------------------------------------------ Performance panel

    public string PerfText
    {
        get
        {
            StatsState s = _st.Stats;
            PresentState p = _st.Present;
            var lines = new List<string>
            {
                $"{(IsCaptureMode ? "Capture" : "KVM stream"),-13}{s.KvmFps,6:0.0} fps ({s.KvmInterval * 1000:0.0} ms)",
                $"{"Game frames",-13}{s.UniqueFps,6:0.0} fps ({s.UniqueInterval * 1000:0.0} ms)",
                $"{"Output",-13}{p.OutputFps,6:0.0} fps @ {p.RefreshHz:0} Hz",
                $"{"Decode",-13}{s.DecodeMs,6:0.00} ms  {s.DecoderName}",
            };
            if (B("srEnabled")) lines.Add($"{"Upscale",-13}{s.SrMs,6:0.00} ms  {s.OutW}x{s.OutH}");
            if (B("nrEnabled")) lines.Add($"{"Neural rend.",-13}{s.NrMs,6:0.00} ms  {s.NrState}");
            if (B("fgEnabled"))
            {
                lines.Add($"{"Frame gen",-13}{p.FgMs,6:0.00} ms  x{p.Multiplier}");
                lines.Add($"{"Added delay",-13}{p.AddedLatencyMs,6:0.0} ms");
                lines.Add($"{"Late frames",-13}{p.Starvations,6}");
            }
            lines.Add($"{"Frame diff",-13}{s.LastDiff,6:0.00}");
            return string.Join("\n", lines);
        }
    }

    // ------------------------------------------------------------------ Settings panel

    public bool ShowStatusBarSetting { get => B("showStatusBar"); set => Set("showStatusBar", value); }
    public bool Vsync { get => B("vsync"); set => Set("vsync", value); }
    public bool TearingUnsupported => !B("vsync") && !_st.TearingSupported;
    public string ConnectionSection => IsCaptureMode ? "CAPTURE CARD" : "CONNECTION";
    public string ConnectionText => IsCaptureMode ? CaptureDeviceName : $"{_s.String("host")}  as {_s.String("user")}";
    public bool CertPinned => _st.CertPinned;
    public string CertText => $"Certificate pinned: {_st.CertPinShort}...";
    public string LogoutText => IsCaptureMode ? "Stop capture (change device or mode)" : "Log out";
    public string GpuText => $"GPU: {_st.Gpu}{(_st.Platform == "windows" ? _st.GpuBackend switch { "cuda" => " (CUDA path)", "d3d12" => " (D3D12 path)", _ => "" } : "")}";
    public string DecoderText => $"Decoder: {(_st.Stats.DecoderName.Length > 0 ? _st.Stats.DecoderName : "-")}";
    public string VfxText => IsApple
        ? $"Frame generation: {(_st.VfxAvailable ? _st.VfxBackend : "unavailable (needs macOS 15.4)")}"
        : IsAmd
            ? $"Frame generation: {(_st.VfxAvailable ? $"AMD FRC, {_st.VfxStatus}" : _st.VfxStatus)}"
            : $"NVIDIA VFX SDK: {(_st.VfxAvailable ? _st.VfxSdkDir : "not found")}";

    // Which GPU path the engine uses on Windows (settings.h GpuPath); read at startup.
    public bool GpuPathShown => _st.Platform == "windows" && _st.EngineAvailable;
    public List<string> GpuPathLabels { get; } = ["Automatic", "NVIDIA (CUDA)", "D3D12 (AMD and other GPUs)"];
    public int GpuPathIndex { get => I("gpuPath"); set { if (value is >= 0 and <= 2) Set("gpuPath", value); } }
    public string GpuPathHint =>
        "Automatic uses an NVIDIA GPU with CUDA (NVIDIA frame generation and super resolution) if there is one, otherwise " +
        "the D3D12 path, with AMD frame generation on Radeon GPUs. Takes effect after a restart.";

    // ------------------------------------------------------------------ Discord presence (Settings panel)

    private PresenceStatus Ps => _presence.Status;
    private void ChangePresence(Action<PresenceSettings> change)
    {
        if (_refreshing) return;
        _presence.Change(change);
        OnPropertyChanged(string.Empty);
    }

    public bool PresenceEnabled { get => _presence.Settings.Enabled; set => ChangePresence(p => p.Enabled = value); }
    public bool PresenceShowAchievements { get => _presence.Settings.ShowAchievements; set => ChangePresence(p => p.ShowAchievements = value); }
    public bool PresenceShowGamerscore { get => _presence.Settings.ShowGamerscore; set => ChangePresence(p => p.ShowGamerscore = value); }
    public bool PresenceShowHome { get => _presence.Settings.ShowHome; set => ChangePresence(p => p.ShowHome = value); }
    public bool PresenceShowStream { get => _presence.Settings.ShowStream; set => ChangePresence(p => p.ShowStream = value); }
    public bool PresenceShowButtons { get => _presence.Settings.ShowButtons; set => ChangePresence(p => p.ShowButtons = value); }
    public string PresenceCustomName { get => _presence.Settings.CustomName; set => ChangePresence(p => p.CustomName = value ?? ""); }
    public List<string> PresenceStatusChoices { get; } = new() { "The game (Playing Halo Infinite)", "The name above" };
    public int PresenceStatusShows
    {
        get => _presence.Settings.StatusShows;
        set { if (value is 0 or 1 && value != PresenceStatusShows) ChangePresence(p => p.StatusShows = value); }
    }

    public bool XboxLinked => Ps.Linked;
    public bool XboxNotLinked => !Ps.Linked;
    public string XboxAccountText => Ps.Linked
        ? (Ps.Gamertag.Length > 0 ? $"Connected to OpenXBL as {Ps.Gamertag}" : "OpenXBL key saved")
        : "No OpenXBL key entered";
    public bool XboxLinking => Ps.Linking;
    public bool CanSaveKey => !Ps.Linking && _apiKeyInput.Trim().Length > 0;
    private string _apiKeyInput = "";
    /// <summary>What's typed in the key box; saved (and then cleared) by Save key.</summary>
    public string ApiKeyInput { get => _apiKeyInput; set => SetProperty(ref _apiKeyInput, value); }
    public string LinkError => Ps.LinkError;
    public bool HasLinkError => Ps.LinkError.Length > 0;

    public bool ShowPresenceStatus => PresenceEnabled;
    public string PresenceDiscordStatus => Ps.Discord.Length > 0 ? $"Discord: {Ps.Discord}" : "Discord: connecting...";
    public bool PresenceDiscordOk => Ps.DiscordOk;
    public string PresenceXboxStatus => Ps.Xbox.Length > 0 ? $"Xbox: {Ps.Xbox}" : "Xbox: checking...";
    public bool PresenceXboxOk => Ps.XboxOk;
    public bool HasPresenceGame => PresenceEnabled && Ps.Game.Length > 0;
    public string PresenceGame => Ps.Game;
    public string PresenceDetail => Ps.Detail;

    private byte[]? _artBytes;
    private Avalonia.Media.Imaging.Bitmap? _art;
    public Avalonia.Media.Imaging.Bitmap? PresenceArt
    {
        get
        {
            byte[]? bytes = HasPresenceGame ? Ps.Art : null;
            if (!ReferenceEquals(bytes, _artBytes))
            {
                _artBytes = bytes;
                _art?.Dispose();
                _art = null;
                if (bytes is not null)
                {
                    try
                    {
                        using var ms = new MemoryStream(bytes);
                        _art = Avalonia.Media.Imaging.Bitmap.DecodeToWidth(ms, 128);
                    }
                    catch (Exception) { _art = null; }  // not an image Avalonia can decode: just no picture
                }
            }
            return _art;
        }
    }
    public bool HasPresenceArt => PresenceArt is not null;

    [RelayCommand]
    private void SaveApiKey()
    {
        if (!CanSaveKey) return;
        _presence.SetApiKey(_apiKeyInput);
        ApiKeyInput = "";
    }

    [RelayCommand]
    private void UnlinkXbox() => _presence.Unlink();

    [RelayCommand]
    private void OpenUrl(string url)
    {
        try
        {
            if (OperatingSystem.IsWindows())
                System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo(url) { UseShellExecute = true });
            else
                System.Diagnostics.Process.Start(OperatingSystem.IsMacOS() ? "open" : "xdg-open", url);
        }
        catch (Exception e) when (e is System.ComponentModel.Win32Exception or InvalidOperationException) { }
    }

    /// <summary>VidBox's output for the presence ("2160p · 120 fps with frame generation"), rounded so it doesn't flicker.</summary>
    private string? StreamSummary()
    {
        if (!IsMain || _st.Stats.OutH <= 0 || _st.Present.OutputFps < 1) return null;
        int fps = (int)(Math.Round(_st.Present.OutputFps / 5) * 5);
        string text = $"{_st.Stats.OutH}p {fps} fps";
        if (B("fgEnabled")) text += " with frame generation";
        if (B("nrEnabled") && _st.Stats.NrState == "Active") text += " · DLSS NR";
        return text;
    }

    [RelayCommand]
    private void ForgetPassword() => _engine.Send("forgetPassword");

    [RelayCommand]
    private void Logout()
    {
        Panel = PanelKind.None;
        _engine.Send("logout");
    }
}
