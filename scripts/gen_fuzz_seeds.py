#!/usr/bin/env python3
import argparse
import os
import struct
import sys

def hdr(ptype, clientid=42, nonce=1, version=1):
    return struct.pack("<BBHI", version, ptype, clientid, nonce & 0xFFFFFFFF)


def chunk_head(rate=48000, frame_size=2, channels=2, size=0, codec=0, sec=1000, nsec=0):
    return struct.pack("<IIIBBHB", sec, nsec, rate, frame_size, channels, size, codec)


def audio(bufferms=100, ptype=1, **kwargs):
    payload = kwargs.pop("payload", b"")
    size = kwargs.pop("size", len(payload))
    return hdr(ptype) + struct.pack("<H", bufferms) + chunk_head(size=size, **kwargs) + payload


def seeds():
    out = {}
    silence = b"\x00" * (480 * 2 * 2)
    out["audio_pcm_valid"] = audio(payload=silence, codec=0)
    out["audio_pcm_empty"] = audio(payload=b"", size=0, codec=0)
    out["audio_opus_valid"] = audio(payload=b"OpusHead" + b"\x00" * 32, size=40, codec=1)
    out["audio_flac_valid"] = audio(payload=b"fLaC\x00\x00\x00\x22" + b"\x00" * 40, size=46, codec=2)
    out["audio_flac_max_size"] = audio(payload=b"fLaC" + b"\x00" * 32, size=65535, codec=2)
    out["audio_44100"] = audio(payload=silence, rate=44100, codec=0)
    out["audio_oversized_rate"] = audio(payload=silence, rate=1000000, codec=0)
    out["audio_invalid_codec"] = audio(payload=silence, codec=3)
    out["audio_bad_frame_size"] = audio(payload=b"\x00" * 16, frame_size=3, channels=2, size=16, codec=0)
    out["audio_truncated_header"] = audio()[:10]
    out["audio_zero_samples"] = audio(payload=silence, rate=0, codec=0)
    out["audio_bufferms_zero"] = audio(bufferms=0, payload=silence, codec=0)
    out["audio_bufferms_max"] = audio(bufferms=65535, payload=silence, codec=0)
    out["client_hello"] = hdr(0, clientid=0, nonce=2) + struct.pack("<BBHI B", 1, 7, 42, 100, 100)
    out["client_request"] = hdr(0, clientid=0, nonce=3) + struct.pack("<BBI", 0, 4, 7)
    out["server_stop"] = hdr(2, clientid=42, nonce=4) + struct.pack("<BB", 1, 0)
    out["server_volume"] = hdr(2, clientid=42, nonce=5) + struct.pack("<BBB", 2, 1, 75)
    out["server_streaminfo"] = hdr(2, clientid=42, nonce=6) + b"pipe:///tmp/snapfifo"
    out["version_zero"] = hdr(1, version=0) + audio()[8:]
    out["empty"] = b""
    out["one_byte"] = b"\x01"
    out["regression_use_after_free"] = bytes.fromhex(
        "0101002a0100f90309007c2c6b005b00000000000264e80101"
        "000101002a0000000200646b2c00000000000301012a00d068"
        "00000000002c00000000"
    )
    return out


def codec_seeds():
    pcm = b"\x00\x10\x20\x30" * 256
    flac = b"fLaC\x80\x00\x00\x22" + b"\x00" * 64
    return {
        "flac_encode_48k": b"\x00" + pcm,
        "flac_encode_44k": b"\x01" + pcm,
        "opus_encode": b"\x02" + pcm,
        "stream_parse": b"\x03pipe:///tmp/snapfifo?codec=flac&sampleformat=44100:2:16",
        "jsonrpc": b"\x04{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"Server.GetStatus\",\"params\":{}}",
        "chunk_decode_opus": b"\x05" + bytes([1]) + b"\x00" * 64,
        "chunk_decode_unknown": b"\x05" + bytes([3]) + b"\x00" * 64,
        "flac_decode": b"\x06" + flac,
        "flac_decode_empty": b"\x06",
        "inputpipe": b"\x07" + pcm,
    }


def main():
    parser = argparse.ArgumentParser(description="Generate deterministic fuzz seeds into a build directory")
    parser.add_argument("out_dir", help="directory to write seed_<name> files into")
    parser.add_argument("targets", nargs="*", choices=("client", "server", "codec"))
    args = parser.parse_args()

    targets = args.targets or ["client", "server", "codec"]
    generators = {"client": seeds, "server": seeds, "codec": codec_seeds}
    for target in targets:
        directory = os.path.join(args.out_dir, target)
        os.makedirs(directory, exist_ok=True)
        for name, data in generators[target]().items():
            with open(os.path.join(directory, "seed_" + name), "wb") as f:
                f.write(data)
    return 0


if __name__ == "__main__":
    sys.exit(main())
