using System.Runtime.InteropServices;
using SoundFlow.Codecs.FFMpeg.Enums;
using SoundFlow.Codecs.FFMpeg.Exceptions;
using SoundFlow.Interfaces;
using SoundFlow.Structs;
using SoundFlow.Codecs.FFMpeg.Native;
using SoundFlow.Utils;

namespace SoundFlow.Codecs.FFMpeg;

/// <summary>
/// An <see cref="ISoundEncoder"/> implementation that uses a native FFmpeg wrapper
/// to encode raw PCM data into various audio formats.
/// </summary>
public sealed class FFmpegEncoder : ISoundEncoder
{
    private readonly SafeEncoderHandle _handle;
    private readonly Stream _stream;
    private readonly FFmpeg.WriteCallback _writeCallback;
    private readonly FFmpeg.SeekCallback? _seekCallback;
    private readonly int _channels;

    /// <summary>
    /// Initializes a new instance of the <see cref="FFmpegEncoder"/> class.
    /// </summary>
    /// <param name="stream">The output stream to write the encoded audio data to.</param>
    /// <param name="formatId">The string identifier of the target audio format (e.g., "mp3", "flac").</param>
    /// <param name="sourceFormat">The format of the raw PCM input data.</param>
    public FFmpegEncoder(Stream stream, string formatId, AudioFormat sourceFormat)
        : this(stream, formatId, sourceFormat, null)
    {
    }

    /// <summary>
    /// Initializes a new instance of the <see cref="FFmpegEncoder"/> class with encoder settings.
    /// </summary>
    /// <param name="stream">The output stream to write the encoded audio data to. A stream that can seek gets the final length into the header of WAV, AIFF, FLAC and MP3 files.</param>
    /// <param name="formatId">The string identifier of the target audio format (e.g., "mp3", "flac").</param>
    /// <param name="sourceFormat">The format of the raw PCM input data.</param>
    /// <param name="options">Bitrate, quality and so on, null keeps the defaults of the codec.</param>
    public unsafe FFmpegEncoder(Stream stream, string formatId, AudioFormat sourceFormat, FFmpegEncoderOptions? options)
    {
        _stream = stream;
        _channels = sourceFormat.Channels;
        _writeCallback = OnWrite;
        _seekCallback = stream.CanSeek ? new FFmpeg.SeekCallback(OnSeek) : null;
        
        _handle = FFmpeg.CreateEncoder();
        if (_handle.IsInvalid)
            throw new InvalidOperationException("Failed to create FFmpeg encoder handle.");
        
        var native = ToNative(options);
        var result = FFmpeg.InitializeEncoderEx(_handle, formatId, options == null ? null : &native, _writeCallback, _seekCallback, IntPtr.Zero,
            sourceFormat.Format, (uint)sourceFormat.Channels, (uint)sourceFormat.SampleRate);
            
        if (result != FFmpegResult.Success)
        {
            var logMessage = $"Failed to initialize FFmpeg encoder for format '{formatId}'. Result: {result}";
            Log.Error(logMessage);
            _handle.Dispose();
            throw new FFmpegException(result, logMessage);
        }
    }

    /// <inheritdoc />
    public bool IsDisposed => _handle.IsClosed;

    /// <inheritdoc />
    public unsafe int Encode(Span<float> samples)
    {
        if (IsDisposed || samples.IsEmpty) return 0;
        
        var frameCount = samples.Length / _channels;
        long framesWritten;

        fixed (float* pSamples = samples)
        {
            var result = FFmpeg.WritePcmFrames(_handle, (IntPtr)pSamples, frameCount, out framesWritten);
            if (result != FFmpegResult.Success)
            {
                throw new FFmpegException(result, $"An unrecoverable error occurred during encoding. Result: {result}");
            }
        }

        return (int)framesWritten * _channels;
    }

    /// <summary>
    /// Writes what is still buffered and the end of the file, and throws when that fails.
    /// Dispose does this too, but it cannot report. Safe to call more than once.
    /// </summary>
    public void Finish()
    {
        if (IsDisposed) return;

        var result = FFmpeg.FinishEncoder(_handle);
        if (result != FFmpegResult.Success)
        {
            throw new FFmpegException(result, $"Failed to finish the encoded file. Result: {result}");
        }
    }

    private static EncoderOptions ToNative(FFmpegEncoderOptions? options)
    {
        var native = new EncoderOptions { StructSize = (uint)Marshal.SizeOf<EncoderOptions>() };
        if (options?.BitRate is { } bitRate)
        {
            native.Flags |= EncoderOptions.HasBitRate;
            native.BitRate = bitRate;
        }
        if (options?.Quality is { } quality)
        {
            native.Flags |= EncoderOptions.HasQuality;
            native.Quality = quality;
        }
        if (options?.CompressionLevel is { } compression)
        {
            native.Flags |= EncoderOptions.HasCompression;
            native.CompressionLevel = compression;
        }
        if (options?.SampleRate is { } sampleRate)
        {
            native.Flags |= EncoderOptions.HasSampleRate;
            native.SampleRate = sampleRate;
        }
        return native;
    }

    private long OnSeek(IntPtr pUserData, long offset, SeekWhence whence)
    {
        try
        {
            return _stream.CanSeek ? _stream.Seek(offset, (SeekOrigin)whence) : -1;
        }
        catch
        {
            Log.Critical("Failed to seek the output stream.");
            return -1;
        }
    }

    private unsafe nuint OnWrite(IntPtr pUserData, IntPtr pBuffer, nuint bytesToWrite)
    {
        try
        {
            var buffer = new ReadOnlySpan<byte>((void*)pBuffer, (int)bytesToWrite);
            _stream.Write(buffer);
            return bytesToWrite;
        }
        catch
        {
            Log.Critical("Failed to write to stream.");
            return 0;
        }
    }
    
    /// <inheritdoc />
    public void Dispose()
    {
        if (IsDisposed) return;
        _handle.Dispose();
        GC.KeepAlive(_writeCallback);
        GC.KeepAlive(_seekCallback);
    }
}