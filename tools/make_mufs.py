"""Create a dedicated 16 MiB raw IDE data disk with an empty MuFS v3."""
import argparse
import struct
from pathlib import Path

BLOCK_SIZE = 4096
BLOCKS = 1024
DATA_START = 12


def write_volume(stream, sb_offset=0):
    """Write a blank volume to a newly created, empty stream."""
    if stream.seek(0, 2) != 0:
        raise ValueError("MuFS creation requires a new empty file")
    bitmap = bytearray(b"\xff" * BLOCK_SIZE)
    for block in range(DATA_START, BLOCKS):
        bitmap[block >> 3] &= ~(1 << (block & 7))
    stream.truncate(16 * 1024 * 1024)
    stream.seek(BLOCK_SIZE)
    stream.write(bitmap)
    stream.seek(sb_offset)
    stream.write(struct.pack("<4s7I", b"MUFS", 3, BLOCK_SIZE, BLOCKS,
                             DATA_START, 64, 32, 1))


def create_disk(path):
    with Path(path).open("xb") as stream:
        write_volume(stream)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, help="new .img file")
    args = parser.parse_args()
    if args.image.suffix.lower() != ".img":
        parser.error("Choose a new .img file")
    try:
        create_disk(args.image)
    except OSError as error:
        parser.error(str(error))
