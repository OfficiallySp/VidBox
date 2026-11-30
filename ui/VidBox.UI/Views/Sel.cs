using Avalonia;
using Avalonia.Controls;
using Avalonia.Controls.Primitives;
using Avalonia.Data;
using Avalonia.Threading;

namespace VidBox.UI.Views;

/// <summary>
/// <c>views:Sel.Index="{Binding X}"</c>: a selection binding for ListBox/ComboBox that stays in sync.
/// A plain <c>SelectedIndex</c> binding loses its selection for good when the control drops it (its items are
/// replaced, or it's shown for the first time) because the binding won't re-deliver a value it already delivered.
/// This re-applies the bound index whenever the control's items change, it's attached, or it falls back to
/// "nothing selected", and passes only real choices (index ≥ 0) back to the view model.
/// </summary>
public static class Sel
{
    public static readonly AttachedProperty<int> IndexProperty =
        AvaloniaProperty.RegisterAttached<SelectingItemsControl, int>(
            "Index", typeof(Sel), -1, defaultBindingMode: BindingMode.TwoWay);

    private static readonly AttachedProperty<bool> HookedProperty =
        AvaloniaProperty.RegisterAttached<SelectingItemsControl, bool>("Hooked", typeof(Sel));

    private static bool _applying;

    static Sel()
    {
        IndexProperty.Changed.AddClassHandler<SelectingItemsControl>((c, _) =>
        {
            Hook(c);
            Apply(c);
        });
    }

    public static int GetIndex(SelectingItemsControl c) => c.GetValue(IndexProperty);
    public static void SetIndex(SelectingItemsControl c, int value) => c.SetValue(IndexProperty, value);

    private static void Hook(SelectingItemsControl c)
    {
        if (c.GetValue(HookedProperty)) return;
        c.SetValue(HookedProperty, true);
        c.PropertyChanged += (_, e) =>
        {
            if (e.Property == SelectingItemsControl.SelectedIndexProperty) OnControlChanged(c);
            else if (e.Property == ItemsControl.ItemsSourceProperty || e.Property == ItemsControl.ItemCountProperty) Later(c);
        };
        c.AttachedToVisualTree += (_, _) => Later(c);
    }

    private static void OnControlChanged(SelectingItemsControl c)
    {
        if (_applying) return;
        int now = c.SelectedIndex;
        if (now < 0)
        {
            Later(c);  // the control dropped its selection; put it back
            return;
        }
        if (now != GetIndex(c)) SetIndex(c, now);  // the user picked something: goes to the view model
    }

    private static void Apply(SelectingItemsControl c)
    {
        int want = GetIndex(c);
        if (want < 0 || want >= c.ItemCount || c.SelectedIndex == want) return;
        _applying = true;
        try { c.SelectedIndex = want; }
        finally { _applying = false; }
    }

    // After the current batch of binding updates, when the items are in place.
    private static void Later(SelectingItemsControl c) => Dispatcher.UIThread.Post(() => Apply(c), DispatcherPriority.Background);
}
