using System.Runtime.InteropServices;
using System.Text;
using SoundFlow.Codecs.FFMpeg.Enums;
using SoundFlow.Codecs.FFMpeg.Exceptions;
using SoundFlow.Enums;
using SoundFlow.Interfaces;
using SoundFlow.Structs;
using SoundFlow.Codecs.FFMpeg.Native;
using SoundFlow.Utils;

namespace SoundFlow.Codecs.FFMpeg;

/// <summary>
/// An <see cref="ISoundDecoder"/> implementation that uses a native FFmpeg wrapper
/// to decode various audio formats.
/// </summary>
public sealed class FFmpegDecoder : ISoundDecoder
{
    private readonly SafeDecoderHandle _handle;
    private readonly Stream _stream;
    private readonly FFmpeg.ReadCallback _readCallback;
    private readonly FFmpeg.SeekCallback? _seekCallback;
    private readonly FFmpeg.MetadataCallback _metadataCallback;

    /// <summary>
    /// Initializes a new instance of the <see cref="FFmpegDecoder"/> class.
    /// </summary>
    /// <param name="stream">The input stream containing the audio data to decode.</param>
    /// <param name="targetFormat">The desired output format for the decoded PCM data.</param>
    public FFmpegDecoder(Stream stream, AudioFormat targetFormat)
    {
        _stream = stream;

        _readCallback = OnRead;
        _metadataCallback = OnMetadata;
        // No callback for a stream that cannot seek, so FFmpeg does not try to.
        _seekCallback = stream.CanSeek ? new FFmpeg.SeekCallback(OnSeek) : null;

        _handle = FFmpeg.CreateDecoder();
        if (_handle.IsInvalid)
            throw new InvalidOperationException("Failed to create FFmpeg decoder handle.");

        var result = FFmpeg.InitializeDecoder(_handle, _readCallback, _seekCallback, IntPtr.Zero,
            targetFormat.Format, out var nativeFormat, out var channels, out var sampleRate);

        if (result != FFmpegResult.Success)
        {
            var logMessage = $"Failed to initialize FFmpeg decoder. Result: {result}";
            Log.Error(logMessage);
            _handle.Dispose();
            throw new FFmpegException(result, logMessage);
        }

        FFmpeg.SetMetadataCallback(_handle, _metadataCallback, IntPtr.Zero);

        SampleFormat = targetFormat.Format = nativeFormat;
        Channels = targetFormat.Channels = (int)channels;
        SampleRate = targetFormat.SampleRate = (int)sampleRate;
        
        var lengthInFrames = FFmpeg.GetLengthInPcmFrames(_handle);
        if (lengthInFrames < 0)
        {
            const string logMessage = "Failed to get stream length, the decoder handle may be invalid.";
            Log.Error(logMessage);
            _handle.Dispose();
            throw new InvalidOperationException(logMessage);
        }

        // MP3 without a length header and raw AAC only get a guess from the bitrate, so count the real length.
        if (_seekCallback != null && FFmpeg.LengthIsEstimated(_handle) != 0)
        {
            var scannedFrames = FFmpeg.ScanLengthInPcmFrames(_handle);
            if (scannedFrames == -2)
            {
                const string logMessage = "Failed to return to the start of the stream after scanning its length.";
                Log.Error(logMessage);
                _handle.Dispose();
                throw new FFmpegException(FFmpegResult.DecoderErrorSeekFailed, logMessage);
            }
            if (scannedFrames > 0) lengthInFrames = scannedFrames;
        }
        Length = (int)(lengthInFrames * Channels);
    }
    
    /// <inheritdoc />
    public bool IsDisposed => _handle.IsClosed;
    
    /// <inheritdoc />
    public int Length { get; }
    
    /// <inheritdoc />
    public SampleFormat SampleFormat { get; }
    
    /// <inheritdoc />
    public int Channels { get; }
    
    /// <inheritdoc />
    public int SampleRate { get; }
    
    /// <inheritdoc />
    public event EventHandler<EventArgs>? EndOfStreamReached;

    /// <summary>
    /// Raised when the stream reports new tags, e.g. a chained Ogg radio stream starting the next song.
    /// It comes from inside <see cref="Decode"/>, on the thread that decodes. The text is one "key=value" per line.
    /// </summary>
    public event EventHandler<string>? MetadataChanged;

    /// <inheritdoc />
    public unsafe int Decode(Span<float> samples)
    {
        if (IsDisposed || samples.IsEmpty) return 0;

        var framesToRead = samples.Length / Channels;
        long framesRead;

        fixed (float* pSamples = samples)
        {
            var result = FFmpeg.ReadPcmFrames(_handle, (IntPtr)pSamples, framesToRead, out framesRead);
            if (result != FFmpegResult.Success)
            {
                throw new FFmpegException(result, $"An unrecoverable error occurred during decoding. Result: {result}");
            }
        }
        
        var samplesRead = (int)framesRead * Channels;
        if (samplesRead == 0)
        {
            EndOfStreamReached?.Invoke(this, EventArgs.Empty);
        }

        return samplesRead;
    }

    /// <summary>
    /// The tags known right now, in the same text format as <see cref="MetadataChanged"/>.
    /// </summary>
    public string GetMetadata()
    {
        if (IsDisposed) return string.Empty;

        // the first call only measures: the size includes the final 0 byte
        var size = FFmpeg.GetMetadata(_handle, Span<byte>.Empty, 0);
        if (size <= 1) return string.Empty;

        var buffer = new byte[size];
        FFmpeg.GetMetadata(_handle, buffer, buffer.Length);
        return Encoding.UTF8.GetString(buffer, 0, size - 1);
    }

    /// <inheritdoc />
    public bool Seek(int sampleOffset)
    {
        if (IsDisposed || !_stream.CanSeek) return false;

        var frameIndex = sampleOffset / Channels;
        var result = FFmpeg.SeekToPcmFrame(_handle, frameIndex);
        return result == FFmpegResult.Success;
    }

    private unsafe nuint OnRead(IntPtr pUserData, IntPtr pBuffer, nuint bytesToRead)
    {
        try
        {
            var buffer = new Span<byte>((void*)pBuffer, (int)bytesToRead);
            return (nuint)_stream.Read(buffer);
        }
        catch
        {
            Log.Critical("Failed to read from stream.");
            // Signal error/EOF to FFmpeg by returning 0. FFmpeg will handle this gracefully as AVERROR_EOF.
            return 0;
        }
    }

    private void OnMetadata(IntPtr pUserData, IntPtr pTags)
    {
        try
        {
            var tags = Marshal.PtrToStringUTF8(pTags);
            if (tags != null)
            {
                MetadataChanged?.Invoke(this, tags);
            }
        }
        catch
        {
            // an exception must not cross into native code
            Log.Critical("Failed to pass on the stream tags.");
        }
    }

    private long OnSeek(IntPtr pUserData, long offset, SeekWhence whence)
    {
        try
        {
            if (!_stream.CanSeek) return -1;
            return _stream.Seek(offset, (SeekOrigin)whence);
        }
        catch
        {
            Log.Critical("Failed to seek stream.");
            return -1;
        }
    }

    /// <inheritdoc />
    public void Dispose()
    {
        if (IsDisposed) return;
        _handle.Dispose();

        // Ensure the delegates are not collected while the native code might still be using them.
        GC.KeepAlive(_readCallback);
        GC.KeepAlive(_seekCallback);
        GC.KeepAlive(_metadataCallback);
    }
}