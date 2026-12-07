from hashlib import file_digest
from lzma import open as lzma_open
from pathlib import Path
from struct import Struct
from sys import argv

BLOCK_SIZE = 4096
DISK_SIZE = 1669332992
BASE_DIGEST = "26aa33d8fc727aa0db78d1cd15b8bdaddfee2634e6f831b1bc060176f6ceb765"
RESULT_DIGEST = "a92b1ee1648c56cd8d05bad379806c93aa120a587dc917e7d7524af646bc99ec"
DELTA_DIGEST = "6b62ea22e853e85e18b00cf9d23a99f1fba52dfc5f50c3d2db433912985f4794"
RECORD = Struct(">II")


def digest(path):
    with path.open("rb") as source:
        return file_digest(source, "sha256").hexdigest()


def restore(image):
    delta = Path(__file__).with_name("v2-blocks.xz")
    if digest(delta) != DELTA_DIGEST:
        raise ValueError("Diagnostic delta SHA-256 mismatch")
    if image.stat().st_size != DISK_SIZE or digest(image) != BASE_DIGEST:
        raise ValueError("Original Armbian disk image SHA-256 mismatch")
    with image.open("r+b") as disk, lzma_open(delta, "rb") as changes:
        last_block = -1
        while header := changes.read(RECORD.size):
            block, length = RECORD.unpack(header)
            offset = block * BLOCK_SIZE
            if block <= last_block or offset >= DISK_SIZE:
                raise ValueError("Unsorted or out-of-range diagnostic block")
            if length != min(BLOCK_SIZE, DISK_SIZE - offset):
                raise ValueError("Invalid diagnostic block size")
            content = changes.read(length)
            if len(content) != length:
                raise ValueError("Truncated diagnostic block")
            disk.seek(offset)
            disk.write(content)
            last_block = block
    if digest(image) != RESULT_DIGEST:
        raise ValueError("Reconstructed diagnostic image SHA-256 mismatch")
    print(f"Verified diagnostic disk image SHA-256 {RESULT_DIGEST}")


if __name__ == "__main__":
    if len(argv) != 2:
        raise SystemExit("Usage: restore-v2.py <uncompressed Armbian .img>")
    restore(Path(argv[1]))
