using SoundFlow.Abstracts;
using SoundFlow.Enums;
using SoundFlow.Structs;
using SoundFlow.Utils;

namespace SoundFlow.Modifiers;

/// <summary>
/// A Parametric Equalizer with support for multiple filter types.
/// </summary>
public sealed class ParametricEqualizer : SoundModifier
{
    /// <inheritdoc />
    public override string Name { get; set; } = "Parametric Equalizer";

    /// <summary>
    /// List of EQ bands applied by this equalizer.
    /// Add and remove bands with <see cref="AddBand"/>, <see cref="AddBands"/> and <see cref="RemoveBand"/>.
    /// The properties of a band can be changed at any time, the new values are used from the next buffer on.
    /// </summary>
    public List<EqualizerBand> Bands { get; private set; } = [];

    // Dictionary mapping Channel Index -> List of BiquadFilters
    private readonly Dictionary<int, List<BiquadFilter>> _filtersPerChannel = [];

    // The values the filters were last set to: a band that differs from its copy here has been changed
    private readonly List<EqualizerBand> _applied = [];

    // The audio thread processes while another thread may change the bands
    private readonly Lock _lock = new();
    private readonly AudioFormat _format;

    /// <summary>
    /// Constructs a new instance of <see cref="ParametricEqualizer"/>.
    /// </summary>
    /// <param name="format">The audio format to process.</param>
    public ParametricEqualizer(AudioFormat format)
    {
        _format = format;
    }

    /// <summary>
    /// Initializes the filters for each channel based on the current EQ bands.
    /// </summary>
    private void InitializeFilters()
    {
        _applied.Clear();
        foreach (var band in Bands)
        {
            _applied.Add(new EqualizerBand(band.Type, band.Frequency, band.GainDb, band.Q, band.S));
        }

        _filtersPerChannel.Clear();
        for (var channel = 0; channel < _format.Channels; channel++)
        {
            _filtersPerChannel[channel] = CreateFilters();
        }
    }

    /// <summary>
    /// Creates the filters of one channel from the values the bands were last set to.
    /// </summary>
    private List<BiquadFilter> CreateFilters()
    {
        var filters = new List<BiquadFilter>();
        foreach (var band in _applied)
        {
            var filter = new BiquadFilter();
            filter.Update(band.Type, _format.SampleRate, band.Frequency, band.Q, band.GainDb, band.S);
            filters.Add(filter);
        }

        return filters;
    }

    /// <summary>
    /// Passes changes of the band properties on to the filters.
    /// The filters keep their state, so the sound does not click.
    /// </summary>
    private void ApplyBandChanges()
    {
        if (Bands.Count != _applied.Count)
        {
            // the list was changed directly, not with AddBand/RemoveBand
            InitializeFilters();
            return;
        }

        for (var i = 0; i < Bands.Count; i++)
        {
            var band = Bands[i];
            var type = band.Type;
            var frequency = band.Frequency;
            var gainDb = band.GainDb;
            var q = band.Q;
            var s = band.S;

            var applied = _applied[i];
            if (type == applied.Type && frequency == applied.Frequency && gainDb == applied.GainDb && q == applied.Q && s == applied.S)
            {
                continue;
            }

            applied.Type = type;
            applied.Frequency = frequency;
            applied.GainDb = gainDb;
            applied.Q = q;
            applied.S = s;
            foreach (var channelFilters in _filtersPerChannel.Values)
            {
                channelFilters[i].Update(type, _format.SampleRate, frequency, q, gainDb, s);
            }
        }
    }

    /// <summary>
    /// A peaking or shelf band at 0 dB does not change the sound.
    /// </summary>
    private static bool IsNeutral(EqualizerBand band)
    {
        return band.GainDb == 0f && band.Type is FilterType.Peaking or FilterType.LowShelf or FilterType.HighShelf;
    }

    /// <inheritdoc/>
    public override void Process(Span<float> buffer, int channels)
    {
        lock (_lock)
        {
            ApplyBandChanges();
            for (var i = 0; i < buffer.Length; i++)
            {
                var channel = i % _format.Channels;
                buffer[i] = ProcessSampleLocked(buffer[i], channel);
            }
        }
    }

    /// <inheritdoc/>
    public override float ProcessSample(float sample, int channel)
    {
        lock (_lock)
        {
            ApplyBandChanges();
            return ProcessSampleLocked(sample, channel);
        }
    }

    private float ProcessSampleLocked(float sample, int channel)
    {
        if (!_filtersPerChannel.TryGetValue(channel, out var channelFilters))
        {
            // Initialize filters for this channel if not already done (lazy init)
            channelFilters = CreateFilters();
            _filtersPerChannel[channel] = channelFilters;
        }

        var processedSample = sample;
        for (var i = 0; i < channelFilters.Count; i++)
        {
            var filtered = channelFilters[i].Process(processedSample);

            // a neutral band still runs, so its state is right when its gain changes, but its rounding noise is not heard
            if (!IsNeutral(_applied[i]))
            {
                processedSample = filtered;
            }
        }

        return processedSample;
    }

    /// <summary>
    /// Adds multiple EQ bands to the equalizer and reinitialize the filters.
    /// </summary>
    /// <param name="bands">The EQ bands to add.</param>
    public void AddBands(IEnumerable<EqualizerBand> bands)
    {
        lock (_lock)
        {
            Bands.AddRange(bands);
            InitializeFilters();
        }
    }

    /// <summary>
    /// Adds an EQ band to the equalizer and reinitialize the filters.
    /// </summary>
    /// <param name="band">The EQ band to add.</param>
    public void AddBand(EqualizerBand band)
    {
        lock (_lock)
        {
            Bands.Add(band);
            InitializeFilters();
        }
    }

    /// <summary>
    /// Removes an EQ band from the equalizer and reinitialize the filters.
    /// </summary>
    /// <param name="band">The EQ band to remove.</param>
    public void RemoveBand(EqualizerBand band)
    {
        lock (_lock)
        {
            Bands.Remove(band);
            InitializeFilters();
        }
    }
}

/// <summary>
/// Represents an EQ band with specific parameters.
/// </summary>
/// <param name="type">The type of filter to apply.</param>
/// <param name="frequency">The center frequency of the EQ band in Hz.</param>
/// <param name="gainDb">The gain of the EQ band in decibels.</param>
/// <param name="q">The quality factor of the EQ band.</param>
/// <param name="s">The gain multiplier (shelf slope) of the EQ band.</param>
public class EqualizerBand(FilterType type, float frequency, float gainDb, float q, float s = 1f)
{
    /// <summary>
    /// The center frequency of the EQ band in Hz.
    /// </summary>
    public float Frequency { get; set; } = frequency;

    /// <summary>
    /// The gain of the EQ band in decibels.
    /// </summary>
    public float GainDb { get; set; } = gainDb;

    /// <summary>
    /// The quality factor of the EQ band.
    /// </summary>
    public float Q { get; set; } = q;

    /// <summary>
    /// The gain multiplier of the EQ band.
    /// </summary>
    public float S { get; set; } = s;

    /// <summary>
    /// The type of filter to apply.
    /// </summary>
    public FilterType Type { get; set; } = type;
}