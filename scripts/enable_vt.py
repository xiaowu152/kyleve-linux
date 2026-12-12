import sys

ADD = [
    "CONFIG_VT=y",
    "CONFIG_VT_CONSOLE=y",
    "CONFIG_HW_CONSOLE=y",
    "CONFIG_FRAMEBUFFER_CONSOLE=y",
    "CONFIG_FONT_8X16=y",
    "CONFIG_DUMMY_CONSOLE=y",
]

DROP = (
    "# CONFIG_VT is not set",
    "# CONFIG_VT_CONSOLE is not set",
    "# CONFIG_VT_CONSOLE_SLEEP is not set",
    "# CONFIG_HW_CONSOLE is not set",
    "# CONFIG_FRAMEBUFFER_CONSOLE is not set",
    "# CONFIG_DUMMY_CONSOLE is not set",
    "# CONFIG_FONT_8X16 is not set",
)

def main(path):
    lines = open(path).read().splitlines()
    out = []
    for line in lines:
        s = line.strip()
        if any(s.startswith(d) for d in DROP):
            continue
        out.append(line)
    have = set(x.split("=")[0].strip() for x in out if "=" in x)
    for a in ADD:
        if a.split("=")[0] not in have:
            out.append(a)
    open(path, "w").write("\n".join(out) + "\n")
    print("defconfig patched:", path)
    for a in ADD:
        print("  +", a)

if __name__ == "__main__":
    main(sys.argv[1])
