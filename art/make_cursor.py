"""The frontend's cursor: a white right-pointing triangle, tinted in the RCSS with image-color.
Usage: make_cursor.py   (writes frontend/ui/cursor.tga)"""
import pathlib, struct

N, SS = 64, 4                                       # 64x64, 4x4 samples a pixel
A, B, C = (23, 20), (23, 44), (43, 32)              # centred, so it flips for a left arrow

def inside(x, y):
    def side(p, q):
        return (q[0] - p[0]) * (y - p[1]) - (q[1] - p[1]) * (x - p[0])
    return side(A, B) <= 0 and side(B, C) <= 0 and side(C, A) <= 0

pixels = bytearray()
for y in range(N):
    for x in range(N):
        hits = sum(inside(x + (i + .5) / SS, y + (j + .5) / SS) for i in range(SS) for j in range(SS))
        pixels += bytes((255, 255, 255, hits * 255 // (SS * SS)))   # BGRA

out = pathlib.Path(__file__).parent.parent / "frontend" / "ui" / "cursor.tga"
# Uncompressed true colour, 32 bits, 8 of alpha, top-left origin.
out.write_bytes(struct.pack("<BBBHHBHHHHBB", 0, 0, 2, 0, 0, 0, 0, 0, N, N, 32, 0x28) + pixels)
print(out)
