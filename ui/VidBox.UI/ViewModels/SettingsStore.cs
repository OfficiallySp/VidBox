using System.Diagnostics;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace VidBox.UI.ViewModels;

/// <summary>
/// Local copy of the engine's settings. A value the user just changed is kept for a moment even if a snapshot
/// still has the old one (the engine applies commands a frame or two later), so controls don't jump back.
/// </summary>
public sealed class SettingsStore
{
    private static readonly long HoldTicks = Stopwatch.Frequency * 3 / 2;  // 1.5 s

    private readonly JsonObject _values = new();
    private readonly Dictionary<string, long> _editedAt = new();

    /// <summary>Takes the engine's values (except recently edited ones). Returns true if anything changed.</summary>
    public bool Update(JsonObject engine)
    {
        long now = Stopwatch.GetTimestamp();
        bool changed = false;
        foreach (var (key, value) in engine)
        {
            if (_editedAt.TryGetValue(key, out long t))
            {
                if (now - t < HoldTicks) continue;
                _editedAt.Remove(key);
            }
            if (_values.TryGetPropertyValue(key, out JsonNode? mine) && JsonNode.DeepEquals(mine, value)) continue;
            _values[key] = value?.DeepClone();
            changed = true;
        }
        return changed;
    }

    public void SetLocal(string key, JsonNode? value)
    {
        // Stored in the same form as the engine's values (parsed JSON). A JsonValue made from a CLR int won't
        // convert to double, so reading it back as a number would throw.
        _values[key] = value is null ? null : JsonNode.Parse(value.ToJsonString());
        _editedAt[key] = Stopwatch.GetTimestamp();
    }

    public JsonNode? this[string key] => _values.TryGetPropertyValue(key, out JsonNode? v) ? v : null;

    public bool Bool(string key) => this[key] is JsonValue v && v.TryGetValue(out bool b) && b;

    public double Double(string key)
    {
        if (this[key] is not JsonValue v || v.GetValueKind() != JsonValueKind.Number) return 0;
        if (v.TryGetValue(out double d)) return d;
        if (v.TryGetValue(out long l)) return l;
        if (v.TryGetValue(out int i)) return i;
        if (v.TryGetValue(out uint u)) return u;
        if (v.TryGetValue(out float f)) return f;
        return double.TryParse(v.ToJsonString(), System.Globalization.NumberStyles.Float,
                               System.Globalization.CultureInfo.InvariantCulture, out d) ? d : 0;
    }

    public int Int(string key) => (int)Math.Round(Double(key));

    public string String(string key) => this[key] is JsonValue v && v.TryGetValue(out string? s) ? s : "";
}
