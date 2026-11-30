using Avalonia;
using VidBox.UI.Native;

namespace VidBox.UI;

internal static class Program
{
    // Checks that run without the UI; results go to vidbox.log in Paths.DataDir.
    private static readonly string[] TestModes = ["selftest", "capture-test", "kvm-audio-test"];

    [STAThread]
    public static int Main(string[] args)
    {
        foreach (string a in args)
        {
            string mode = a.TrimStart('-', '/');
            if (TestModes.Contains(mode, StringComparer.OrdinalIgnoreCase)) return RunTest(mode.ToLowerInvariant());
        }
        return BuildAvaloniaApp().StartWithClassicDesktopLifetime(args);
    }

    public static AppBuilder BuildAvaloniaApp() =>
        AppBuilder.Configure<App>()
            .UsePlatformDetect()
            .LogToTrace();

    private static int RunTest(string mode)
    {
        try
        {
            return VidBoxCore.vb_run_test(mode);
        }
        catch (DllNotFoundException)
        {
            return 2;  // the engine library (or, on Windows, FFmpeg) missing next to the app
        }
    }
}
