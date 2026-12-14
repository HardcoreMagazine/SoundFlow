using System.Runtime.InteropServices;

namespace SoundFlow.Codecs.FFMpeg.Native;

/// <summary>
/// Mirrors SF_EncoderOptions of the native library. A value counts only when its bit is set in <see cref="Flags"/>.
/// </summary>
[StructLayout(LayoutKind.Sequential)]
internal struct EncoderOptions
{
    public const uint HasBitRate = 0x01;
    public const uint HasQuality = 0x02;
    public const uint HasCompression = 0x04;
    public const uint HasSampleRate = 0x08;

    public uint StructSize;
    public uint Flags;
    public int BitRate;
    public float Quality;
    public int CompressionLevel;
    public int SampleRate;
}