using Avalonia;
using Avalonia.Controls;
using Avalonia.Controls.ApplicationLifetimes;
using Avalonia.Layout;
using Avalonia.Markup.Xaml;
using VidBox.UI.Native;
using VidBox.UI.ViewModels;
using VidBox.UI.Views;

namespace VidBox.UI;

public partial class App : Application
{
    public override void Initialize() => AvaloniaXamlLoader.Load(this);

    public override void OnFrameworkInitializationCompleted()
    {
        // A bug in a binding or a handler shouldn't take the video session down with it: log it and carry on.
        Avalonia.Threading.Dispatcher.UIThread.UnhandledException += (_, e) =>
        {
            LogError(e.Exception);
            e.Handled = true;
        };

        if (ApplicationLifetime is IClassicDesktopStyleApplicationLifetime desktop)
        {
            var engine = new Engine();
            string? error = engine.Start();
            if (error is not null && !engine.Started)
            {
                desktop.MainWindow = ErrorWindow(error);
            }
            else
            {
                var vm = new MainViewModel(engine, error);
                desktop.MainWindow = new MainWindow { DataContext = vm };
                desktop.ShutdownRequested += (_, _) => vm.Shutdown();
            }
        }
        base.OnFrameworkInitializationCompleted();
    }

    private static void LogError(Exception ex)
    {
        try
        {
            string dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "VidBox");
            Directory.CreateDirectory(dir);
            File.AppendAllText(Path.Combine(dir, "ui-errors.log"), $"[{DateTime.Now:yyyy-MM-dd HH:mm:ss}] {ex}\n\n");
        }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
    }

    private static Window ErrorWindow(string message) => new()
    {
        Title = "VidBox",
        Width = 560,
        SizeToContent = SizeToContent.Height,
        WindowStartupLocation = WindowStartupLocation.CenterScreen,
        Content = new StackPanel
        {
            Margin = new Thickness(24),
            Spacing = 12,
            Children =
            {
                new TextBlock { Text = "VidBox can't start", FontSize = 20, FontWeight = Avalonia.Media.FontWeight.SemiBold },
                new SelectableTextBlock { Text = message, TextWrapping = Avalonia.Media.TextWrapping.Wrap },
            },
        },
    };
}
