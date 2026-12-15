using System;
using System.Buffers;
using System.Buffers.Binary;
using System.Text;

namespace CsharpcCoreLib;

// The signed Unix x64 CoreLib has already discarded its big-endian packed text paths.
// Keep the Encoding fallback machinery and use Rune's upstream scalar transcoders.
public static unsafe class UpstreamEndianText
{
    public static nuint GetIndexOfFirstNonAsciiByte(byte* source, nuint length)
    {
        nuint i = 0;
        while (i < length && source[i] <= 0x7f) i++;
        return i;
    }

    public static nuint GetIndexOfFirstNonAsciiChar(char* source, nuint length)
        => GetIndexOfFirstNonChar(source, length, 0x7f);

    public static nuint GetIndexOfFirstNonLatin1Char(char* source, nuint length)
        => GetIndexOfFirstNonChar(source, length, 0xff);

    private static nuint GetIndexOfFirstNonChar(char* source, nuint length, uint max)
    {
        nuint i = 0;
        while (i < length && source[i] <= max) i++;
        return i;
    }

    public static nuint WidenAsciiToUtf16(byte* source, char* destination, nuint length)
    {
        nuint i = 0;
        while (i < length && source[i] <= 0x7f)
        {
            destination[i] = (char)source[i];
            i++;
        }
        return i;
    }

    public static void WidenLatin1ToUtf16(byte* source, char* destination, nuint length)
    {
        for (nuint i = 0; i < length; i++) destination[i] = (char)source[i];
    }

    public static nuint NarrowUtf16ToAscii(char* source, byte* destination, nuint length)
        => Narrow(source, destination, length, 0x7f);

    public static nuint NarrowUtf16ToLatin1(char* source, byte* destination, nuint length)
        => Narrow(source, destination, length, 0xff);

    private static nuint Narrow(char* source, byte* destination, nuint length, uint max)
    {
        nuint i = 0;
        while (i < length && source[i] <= max)
        {
            destination[i] = (byte)source[i];
            i++;
        }
        return i;
    }

    public static OperationStatus TranscodeToUtf16(byte* source, int length, char* destination, int capacity,
        out byte* sourceRemaining, out char* destinationRemaining)
    {
        var status = OperationStatus.Done;
        while (length != 0)
        {
            status = Rune.DecodeFromUtf8(new ReadOnlySpan<byte>(source, length), out Rune rune, out int consumed);
            if (status != OperationStatus.Done) break;
            if (!rune.TryEncodeToUtf16(new Span<char>(destination, capacity), out int written))
            {
                status = OperationStatus.DestinationTooSmall;
                break;
            }
            source += consumed;
            length -= consumed;
            destination += written;
            capacity -= written;
        }
        sourceRemaining = source;
        destinationRemaining = destination;
        return status;
    }

    public static OperationStatus TranscodeToUtf8(char* source, int length, byte* destination, int capacity,
        out char* sourceRemaining, out byte* destinationRemaining)
    {
        var status = OperationStatus.Done;
        while (length != 0)
        {
            status = Rune.DecodeFromUtf16(new ReadOnlySpan<char>(source, length), out Rune rune, out int consumed);
            if (status != OperationStatus.Done) break;
            if (!rune.TryEncodeToUtf8(new Span<byte>(destination, capacity), out int written))
            {
                status = OperationStatus.DestinationTooSmall;
                break;
            }
            source += consumed;
            length -= consumed;
            destination += written;
            capacity -= written;
        }
        sourceRemaining = source;
        destinationRemaining = destination;
        return status;
    }

    public static byte* GetPointerToFirstInvalidByte(byte* source, int length, out int utf16Adjustment, out int scalarAdjustment)
    {
        utf16Adjustment = scalarAdjustment = 0;
        while (length != 0)
        {
            if (Rune.DecodeFromUtf8(new ReadOnlySpan<byte>(source, length), out Rune rune, out int consumed) != OperationStatus.Done) break;
            int units = rune.Utf16SequenceLength;
            utf16Adjustment += units - consumed;
            scalarAdjustment += 1 - units;
            source += consumed;
            length -= consumed;
        }
        return source;
    }

    public static char* GetPointerToFirstInvalidChar(char* source, int length, out long utf8Adjustment, out int scalarAdjustment)
    {
        utf8Adjustment = scalarAdjustment = 0;
        while (length != 0)
        {
            if (Rune.DecodeFromUtf16(new ReadOnlySpan<char>(source, length), out Rune rune, out int consumed) != OperationStatus.Done) break;
            utf8Adjustment += rune.Utf8SequenceLength - consumed;
            scalarAdjustment += 1 - consumed;
            source += consumed;
            length -= consumed;
        }
        return source;
    }

    public static uint ConstructBase64Result(uint a, uint b, uint c, uint d)
    {
        uint packed = a | (b << 8) | (c << 16) | (d << 24);
        return FromLittleEndian(packed);
    }

    public static void WritePackedBase64Chars(void* destination, uint packed)
    {
        ushort* chars = (ushort*)destination;
        chars[0] = (ushort)packed;
        chars[1] = (ushort)(packed >> 16);
    }

    public static void WritePackedBase64Chars(void* destination, ulong packed)
    {
        ushort* chars = (ushort*)destination;
        for (int i = 0; i < 4; i++, packed >>= 16) chars[i] = (ushort)packed;
    }

    public static void WritePackedBase64Bytes(void* destination, ushort packed)
    {
        byte* bytes = (byte*)destination;
        bytes[0] = (byte)packed;
        bytes[1] = (byte)(packed >> 8);
    }

    public static void NormalizeParsedGuid(Span<byte> bytes)
    {
        if (BitConverter.IsLittleEndian) return;
        // Guid's first three fields are native integers; the remaining eight bytes are already in order.
        Swap(bytes, 0, 3);
        Swap(bytes, 1, 2);
        Swap(bytes, 4, 5);
        Swap(bytes, 6, 7);
    }

    private static void Swap(Span<byte> bytes, int a, int b)
    {
        byte first = bytes[a];
        bytes[a] = bytes[b];
        bytes[b] = first;
    }

    public static ushort FromLittleEndian(ushort value) => BitConverter.IsLittleEndian ? value : BinaryPrimitives.ReverseEndianness(value);
    public static short FromLittleEndian(short value) => BitConverter.IsLittleEndian ? value : BinaryPrimitives.ReverseEndianness(value);
    public static uint FromLittleEndian(uint value) => BitConverter.IsLittleEndian ? value : BinaryPrimitives.ReverseEndianness(value);
    public static ulong FromLittleEndian(ulong value) => BitConverter.IsLittleEndian ? value : BinaryPrimitives.ReverseEndianness(value);
    public static double FromLittleEndian(double value) => BitConverter.IsLittleEndian ? value :
        BitConverter.Int64BitsToDouble(BinaryPrimitives.ReverseEndianness(BitConverter.DoubleToInt64Bits(value)));
}
