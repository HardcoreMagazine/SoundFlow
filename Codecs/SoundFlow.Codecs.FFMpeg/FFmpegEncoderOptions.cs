namespace SoundFlow.Codecs.FFMpeg;

/// <summary>
/// Settings of an <see cref="FFmpegEncoder"/>. What is not set keeps the default of the codec.
/// </summary>
public sealed class FFmpegEncoderOptions
{
    /// <summary>
    /// Bits per second, for MP3 (constant bitrate) and Opus.
    /// </summary>
    public int? BitRate { get; init; }

    /// <summary>
    /// Quality on the scale of oggenc (-1 to 10), for Vorbis.
    /// </summary>
    public float? Quality { get; init; }

    /// <summary>
    /// Compression level, for FLAC (0 to 12).
    /// </summary>
    public int? CompressionLevel { get; init; }

    /// <summary>
    /// The sound is resampled to this rate, when the codec allows it.
    /// </summary>
    public int? SampleRate { get; init; }
}