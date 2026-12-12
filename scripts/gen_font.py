import re
import sys

src_path, out_path = sys.argv[1], sys.argv[2]
src = open(src_path, encoding="latin-1").read()
body = src[src.index("fontdata_8x16[FONTDATAMAX] = {"):]
body = body[:body.index("};")
vals = re.findall(r"0x([0-9a-fA-F]{2})", body)
data = [int(v, 16) for v in vals][:4096]
with open(out_path, "w") as f:
    f.write("const unsigned char fontdata_8x16[4096] = {\n")
    for i in range(0, 4096, 16):
        f.write("  " + ",".join("0x%02x" % b for b in data[i:i+16]) + ",\n")
    f.write("};\n")
print("font bytes:", len(data))
