namespace VidBox.UI.Native;

/// <summary>Per-platform names and folders. Mirrors AppDataDir() in src/platform/platform_*.cpp.</summary>
public static class Paths
{
    /// <summary>The engine library's file name on this platform.</summary>
    public static string EngineFile =>
        OperatingSystem.IsWindows() ? "VidBoxCore.dll" :
        OperatingSystem.IsMacOS() ? "libVidBoxCore.dylib" : "libVidBoxCore.so";

    /// <summary>
    /// Settings and logs: %APPDATA%\VidBox (Windows), ~/Library/Application Support/VidBox (macOS),
    /// $XDG_CONFIG_HOME/VidBox or ~/.config/VidBox (Linux).
    /// </summary>
    public static string DataDir
    {
        get
        {
            string home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
            string baseDir;
            if (OperatingSystem.IsWindows())
                baseDir = Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData);
            else if (OperatingSystem.IsMacOS())
                baseDir = Path.Combine(home, "Library", "Application Support");
            else
                baseDir = Environment.GetEnvironmentVariable("XDG_CONFIG_HOME") is { Length: > 0 } xdg && Path.IsPathRooted(xdg)
                    ? xdg
                    : Path.Combine(home, ".config");
            return Path.Combine(baseDir, "VidBox");
        }
    }

    public static string LogFile => Path.Combine(DataDir, "vidbox.log");
}
