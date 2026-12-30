"""zstd decompression for the .kfclvl checkers: the standard library's compression.zstd on Python 3.14+,
otherwise the zstandard package (python -m pip install zstandard)."""
import sys

try:
    from compression.zstd import ZstdError, decompress
except ImportError:
    try:
        import zstandard
    except ImportError:
        sys.exit(f"{sys.argv[0]}: needs Python 3.14 or newer (compression.zstd), or the zstandard package on "
                 f"Python {sys.version_info.major}.{sys.version_info.minor}: python -m pip install zstandard")

    ZstdError = zstandard.ZstdError

    def decompress(data):
        """Every frame in data, like compression.zstd.decompress; a frame cut short raises ZstdError."""
        out = []
        data = bytes(data)
        while data:
            frame = zstandard.ZstdDecompressor().decompressobj()
            out.append(frame.decompress(data))
            if not frame.eof:
                raise ZstdError("zstd data ends inside a frame")
            data = frame.unused_data
        return b"".join(out)
