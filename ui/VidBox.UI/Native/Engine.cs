using System.Runtime.InteropServices;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace VidBox.UI.Native;

/// <summary>
/// P/Invoke surface of the engine library (src/vidbox_api.h). .NET adds the platform's prefix and extension:
/// VidBoxCore.dll on Windows, libVidBoxCore.so on Linux, libVidBoxCore.dylib on macOS.
/// </summary>
internal static partial class VidBoxCore
{
    private const string Dll = "VidBoxCore";
    public const int ExpectedApiVersion = 1;

    [LibraryImport(Dll)] public static partial int vb_api_version();
    [LibraryImport(Dll)] public static partial int vb_start();
    [LibraryImport(Dll)] public static partial void vb_stop();
    [LibraryImport(Dll)] public static partial nint vb_attach(nint parent);
    [LibraryImport(Dll)] public static partial void vb_detach();
    [LibraryImport(Dll, StringMarshalling = StringMarshalling.Utf8)] public static partial void vb_command(string json);
    [LibraryImport(Dll)] public static partial nint vb_get_state();
    [LibraryImport(Dll)] public static partial void vb_free(nint p);
    [LibraryImport(Dll, StringMarshalling = StringMarshalling.Utf8)] public static partial int vb_run_test(string name);
}

/// <summary>
/// The native engine. It runs on its own thread; every call here returns immediately. Actions are queued with
/// <see cref="Send"/> and their results show up in later <see cref="Poll"/> snapshots.
/// With VIDBOX_SIMULATE=1 it's a <see cref="SimulatedEngine"/> instead: made-up state for working on the UI anywhere.
/// </summary>
public sealed class Engine
{
    public static readonly JsonSerializerOptions Json = new(JsonSerializerDefaults.Web);

    private readonly SimulatedEngine? _sim =
        Environment.GetEnvironmentVariable("VIDBOX_SIMULATE") == "1"
            ? new SimulatedEngine(Environment.GetEnvironmentVariable("VIDBOX_SIMULATE_GPU"))
            : null;

    public bool Started { get; private set; }

    /// <summary>Starts the engine. Returns an error message, or null on success.</summary>
    public string? Start()
    {
        if (_sim is not null)
        {
            Started = true;
            return null;
        }
        try
        {
            int version = VidBoxCore.vb_api_version();
            if (version != VidBoxCore.ExpectedApiVersion)
                return $"{Paths.EngineFile} has API version {version}, this UI needs {VidBoxCore.ExpectedApiVersion}. Rebuild both.";
            int rc = VidBoxCore.vb_start();
            Started = true;  // even on failure: the state carries the reason, and vb_stop cleans up
            if (rc != 0)
                return Poll()?.FatalError is { Length: > 0 } e ? e : $"The VidBox engine failed to start (see {Paths.LogFile}).";
            return null;
        }
        catch (DllNotFoundException ex)
        {
            return OperatingSystem.IsWindows()
                ? "VidBoxCore.dll (or a DLL it needs, such as FFmpeg's) was not found next to VidBox.exe.\n\n" + ex.Message
                : $"{Paths.EngineFile} was not found next to the VidBox app.\n\n" + ex.Message;
        }
        catch (EntryPointNotFoundException ex)
        {
            string script = OperatingSystem.IsWindows() ? "build.cmd" : "build.sh";
            return $"{Paths.EngineFile} is out of date. Rebuild it with {script}.\n\n" + ex.Message;
        }
    }

    public void Stop()
    {
        if (!Started) return;
        Started = false;
        if (_sim is null) VidBoxCore.vb_stop();
    }

    // The simulated engine has no video window: the UI's video area stays empty.
    public nint Attach(nint parent) => Started && _sim is null ? VidBoxCore.vb_attach(parent) : 0;
    public void Detach() { if (Started && _sim is null) VidBoxCore.vb_detach(); }

    /// <summary>Queues a command: <c>Send("login", new { host, user, password, remember })</c>.</summary>
    public void Send(string cmd, object? args = null)
    {
        if (!Started) return;
        JsonObject o = args is null ? new JsonObject() : JsonSerializer.SerializeToNode(args, Json)!.AsObject();
        o["cmd"] = cmd;
        if (_sim is not null) _sim.Command(o);
        else VidBoxCore.vb_command(o.ToJsonString());
    }

    public void SetSetting(string key, JsonNode? value) =>
        Send("setSettings", new { values = new JsonObject { [key] = value } });

    public EngineState? Poll()
    {
        if (!Started) return null;
        if (_sim is not null) return Parse(_sim.State());
        nint p = VidBoxCore.vb_get_state();
        if (p == 0) return null;
        try
        {
            return Parse(Marshal.PtrToStringUTF8(p));
        }
        finally
        {
            VidBoxCore.vb_free(p);
        }
    }

    private static EngineState? Parse(string? text)
    {
        try
        {
            return text is null ? null : JsonSerializer.Deserialize<EngineState>(text, Json);
        }
        catch (JsonException)
        {
            return null;
        }
    }
}
