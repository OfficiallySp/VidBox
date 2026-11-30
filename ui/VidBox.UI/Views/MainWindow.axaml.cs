using System.Runtime.InteropServices;
using Avalonia;
using Avalonia.Controls;
using Avalonia.Input;
using Avalonia.Interactivity;
using Avalonia.Threading;
using VidBox.UI.ViewModels;

namespace VidBox.UI.Views;

public partial class MainWindow : Window
{
    private WindowState _beforeFullscreen = WindowState.Normal;
    private MainViewModel? _vm;
    private readonly DispatcherTimer _fullscreenTimer;
    private DateTime _showBarUntil;

    public MainWindow()
    {
        InitializeComponent();
        // The engine must stop while this window's handle (the video window's parent) still exists.
        Closing += (_, _) => _vm?.Shutdown();
        // F11 / Esc wherever the focus is in this window (or nowhere). Over the video the engine window has the
        // keyboard; it reports F11 itself (MainViewModel.ToggleFullscreenRequested) and forwards Esc to the console.
        AddHandler(KeyDownEvent, OnWindowKeyDown, RoutingStrategies.Tunnel, handledEventsToo: true);
        _fullscreenTimer = new DispatcherTimer(TimeSpan.FromMilliseconds(100), DispatcherPriority.Input, (_, _) => UpdateFullscreenBar());
        if (!OperatingSystem.IsWindows())
            AddHandler(PointerMovedEvent, (_, e) => _lastPointer = e.GetPosition(this), RoutingStrategies.Tunnel, handledEventsToo: true);
        // macOS draws its own window buttons (top left) into the extended client area: drop ours and make room.
        if (OperatingSystem.IsMacOS())
        {
            CaptionButtons.IsVisible = false;
            TitleContent.Margin = new Thickness(78, 0, 0, 0);
        }
    }

    private Point? _lastPointer;

    protected override void OnOpened(EventArgs e)
    {
        base.OnOpened(e);
        StyleTitleBar();
    }

    // The title bar itself is drawn in MainWindow.axaml; this darkens the remaining native frame and gives the window
    // edge the app's border colour (VbBorder). The border colour needs Windows 11.
    private void StyleTitleBar()
    {
        if (!OperatingSystem.IsWindows() || TryGetPlatformHandle()?.Handle is not { } hwnd || hwnd == IntPtr.Zero) return;
        int dark = 1;
        DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, ref dark, sizeof(int));
        SetDwmColor(hwnd, DWMWA_BORDER_COLOR, "VbBorder");
    }

    private void SetDwmColor(IntPtr hwnd, int attribute, string brushKey)
    {
        if (!this.TryFindResource(brushKey, out object? res) || res is not Avalonia.Media.ISolidColorBrush brush) return;
        Avalonia.Media.Color c = brush.Color;
        int colorref = c.R | (c.G << 8) | (c.B << 16);  // COLORREF is 0x00BBGGRR
        DwmSetWindowAttribute(hwnd, attribute, ref colorref, sizeof(int));
    }

    private const int DWMWA_USE_IMMERSIVE_DARK_MODE = 20;
    private const int DWMWA_BORDER_COLOR = 34;

    [DllImport("dwmapi.dll")]
    private static extern int DwmSetWindowAttribute(IntPtr hwnd, int attribute, ref int value, int size);

    private void OnMinimizeClick(object? sender, RoutedEventArgs e) => WindowState = WindowState.Minimized;

    private void OnMaximizeClick(object? sender, RoutedEventArgs e) =>
        WindowState = WindowState == WindowState.Maximized ? WindowState.Normal : WindowState.Maximized;

    private void OnCloseClick(object? sender, RoutedEventArgs e) => Close();

    protected override void OnDataContextChanged(EventArgs e)
    {
        base.OnDataContextChanged(e);
        if (_vm is not null) _vm.ToggleFullscreenRequested -= ToggleFullscreen;
        _vm = DataContext as MainViewModel;
        if (_vm is null) return;
        Video.Engine = _vm.Engine;
        _vm.ToggleFullscreenRequested += ToggleFullscreen;
    }

    protected override void OnPropertyChanged(AvaloniaPropertyChangedEventArgs change)
    {
        base.OnPropertyChanged(change);
        if (change.Property == IsActiveProperty)
        {
            TitleBar.Classes.Set("inactive", !IsActive);
            return;
        }
        if (change.Property != WindowStateProperty) return;
        bool max = WindowState == WindowState.Maximized;
        MaximizeButton.Content = max ? "" : "";
        ToolTip.SetTip(MaximizeButton, max ? "Restore" : "Maximize");
        Avalonia.Automation.AutomationProperties.SetName(MaximizeButton, max ? "Restore" : "Maximize");
        bool full = WindowState == WindowState.FullScreen;
        if (_vm is not null) _vm.IsFullscreen = full;
        if (full)
        {
            _showBarUntil = DateTime.UtcNow.AddSeconds(3);  // show where the exit is, then hide
            _fullscreenTimer.Start();
        }
        else
        {
            _fullscreenTimer.Stop();
            FullscreenBar.IsOpen = false;
        }
    }

    private void OnWindowKeyDown(object? sender, KeyEventArgs e)
    {
        // VS Code layout shortcuts (only reach here while the focus is outside the video).
        if (e.KeyModifiers == KeyModifiers.Control && _vm is not null && _vm.IsMain)
        {
            if (e.Key == Key.B) { _vm.ToggleSidebarCommand.Execute(null); e.Handled = true; return; }
            if (e.Key == Key.J) { _vm.TogglePerfCommand.Execute(null); e.Handled = true; return; }
        }
        if (e.Key == Key.F11 || (e.Key == Key.Escape && WindowState == WindowState.FullScreen))
        {
            ToggleFullscreen();
            e.Handled = true;
        }
    }

    private void ToggleFullscreen()
    {
        if (WindowState == WindowState.FullScreen)
        {
            WindowState = _beforeFullscreen;
        }
        else
        {
            _beforeFullscreen = WindowState;
            WindowState = WindowState.FullScreen;
        }
    }

    // In full screen the toolbar is hidden; the exit bar appears while the cursor is at the top of the screen.
    // The cursor is usually over the native video window, which Avalonia gets no pointer events from, so poll it.
    private void UpdateFullscreenBar()
    {
        if (WindowState != WindowState.FullScreen || !IsActive && DateTime.UtcNow > _showBarUntil)
        {
            FullscreenBar.IsOpen = false;
            return;
        }
        bool show = DateTime.UtcNow < _showBarUntil;
        if (!show && CursorInWindow() is { } p)
        {
            double x = p.X, y = p.Y;
            bool inside = x >= 0 && x <= Bounds.Width && y >= -1 && y <= Bounds.Height;
            // Open at the very top edge; once open, stay open while the cursor is within the bar's area.
            show = inside && (y <= 3 || (FullscreenBar.IsOpen && y <= 90));
        }
        if (FullscreenBar.IsOpen != show) FullscreenBar.IsOpen = show;
    }

    // The cursor in window coordinates (DIPs). On Windows it's polled, since over the engine's child window Avalonia
    // sees no pointer events. Elsewhere the engine has no native video view yet, so the last pointer event will do.
    private Point? CursorInWindow()
    {
        if (!OperatingSystem.IsWindows()) return _lastPointer;
        if (!GetCursorPos(out POINT pt)) return null;
        PixelPoint top = this.PointToScreen(new Point(0, 0));
        double scale = RenderScaling;
        return new Point((pt.X - top.X) / scale, (pt.Y - top.Y) / scale);
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct POINT { public int X, Y; }

    [DllImport("user32.dll")]
    private static extern bool GetCursorPos(out POINT pt);
}
