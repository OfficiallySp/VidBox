using System.Runtime.InteropServices;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace VidBox.UI.Native;

/// <summary>P/Invoke surface of VidBoxCore.dll (src/vidbox_api.h).</summary>
internal static partial class VidBoxCore
{
    private const string Dll = "VidBoxCore.dll";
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
/// </summary>
public sealed class Engine
{
    public static readonly JsonSerializerOptions Json = new(JsonSerializerDefaults.Web);

    public bool Started { get; private set; }

    /// <summary>Starts the engine. Returns an error message, or null on success.</summary>
    public string? Start()
    {
        try
        {
            int version = VidBoxCore.vb_api_version();
            if (version != VidBoxCore.ExpectedApiVersion)
                return $"VidBoxCore.dll has API version {version}, this UI needs {VidBoxCore.ExpectedApiVersion}. Rebuild both.";
            int rc = VidBoxCore.vb_start();
            Started = true;  // even on failure: the state carries the reason, and vb_stop cleans up
            if (rc != 0)
                return Poll()?.FatalError is { Length: > 0 } e ? e : "The VidBox engine failed to start (see %APPDATA%\\VidBox\\vidbox.log).";
            return null;
        }
        catch (DllNotFoundException ex)
        {
            return "VidBoxCore.dll (or a DLL it needs, such as FFmpeg's) was not found next to VidBox.exe.\n\n" + ex.Message;
        }
        catch (EntryPointNotFoundException ex)
        {
            return "VidBoxCore.dll is out of date. Rebuild it with build.cmd.\n\n" + ex.Message;
        }
    }

    public void Stop()
    {
        if (!Started) return;
        Started = false;
        VidBoxCore.vb_stop();
    }

    public nint Attach(nint parent) => Started ? VidBoxCore.vb_attach(parent) : 0;
    public void Detach() { if (Started) VidBoxCore.vb_detach(); }

    /// <summary>Queues a command: <c>Send("login", new { host, user, password, remember })</c>.</summary>
    public void Send(string cmd, object? args = null)
    {
        if (!Started) return;
        JsonObject o = args is null ? new JsonObject() : JsonSerializer.SerializeToNode(args, Json)!.AsObject();
        o["cmd"] = cmd;
        VidBoxCore.vb_command(o.ToJsonString());
    }

    public void SetSetting(string key, JsonNode? value) =>
        Send("setSettings", new { values = new JsonObject { [key] = value } });

    public EngineState? Poll()
    {
        if (!Started) return null;
        nint p = VidBoxCore.vb_get_state();
        if (p == 0) return null;
        try
        {
            string? text = Marshal.PtrToStringUTF8(p);
            return text is null ? null : JsonSerializer.Deserialize<EngineState>(text, Json);
        }
        catch (JsonException)
        {
            return null;
        }
        finally
        {
            VidBoxCore.vb_free(p);
        }
    }
}
