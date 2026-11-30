using Avalonia.Controls;
using Avalonia.Platform;

namespace VidBox.UI.Native;

/// <summary>
/// Hosts the engine's video window (a D3D11 swap chain paced by the engine thread) as a child window.
/// Nothing can be drawn over this area (it's a separate native window), so panels sit beside it.
/// The handle is an HWND on Windows, an X11 window on Linux and an NSView on macOS (see vb_attach). Engines that
/// have no video view yet return 0, and the default native control stays in place.
/// </summary>
public sealed class VideoHost : NativeControlHost
{
    public Engine? Engine { get; set; }

    private nint _attached;

    private static string HandleDescriptor =>
        OperatingSystem.IsWindows() ? "HWND" : OperatingSystem.IsMacOS() ? "NSView" : "XID";

    protected override IPlatformHandle CreateNativeControlCore(IPlatformHandle parent)
    {
        nint hwnd = Engine?.Attach(parent.Handle) ?? 0;
        if (hwnd == 0) return base.CreateNativeControlCore(parent);
        _attached = hwnd;
        return new PlatformHandle(hwnd, HandleDescriptor);
    }

    protected override void DestroyNativeControlCore(IPlatformHandle control)
    {
        if (_attached != 0 && control.Handle == _attached)
        {
            // The engine owns the window: give it back rather than destroying it.
            Engine?.Detach();
            _attached = 0;
            return;
        }
        base.DestroyNativeControlCore(control);
    }
}
