"""生成安装包的图形资源：欢迎页位图与程序图标。

为什么要自己画：MUI2 不给位图时用的是 NSIS 自带那张默认图（老式灰底小图标），在 150% 缩放的
机器上一拉伸就更糊。这里按 2 倍像素出图——同样的位图，缩小比放大清晰，100% 与 150% 屏上都清楚。

所有尺寸都写成"设计单位"，实际像素乘以 SCALE；文字用 textlength 实测宽度后自动缩字号，
避免把标题顶出画布。

输出目录：默认 <仓库>/pack/work/assets（打包中间物），可用第一个参数覆盖。
用法：python scripts/make_assets.py [输出目录]
"""

import os
import sys

from PIL import Image, ImageDraw, ImageFont

SCALE = 2
DEFAULT_OUT_DIR = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "pack", "work", "assets"
)
FONT_REGULAR = r"C:\Windows\Fonts\msyh.ttc"
FONT_BOLD = r"C:\Windows\Fonts\msyhbd.ttc"

INK = (24, 28, 35)          # 主背景：近黑的深蓝灰
INK_TOP = (36, 42, 54)      # 渐变上端
PANEL = (44, 52, 66)        # 图标底板
ACCENT = (214, 64, 69)      # 录制红
TEXT = (247, 248, 250)
MUTED = (163, 170, 182)


def font(path, size):
    return ImageFont.truetype(path, size)


def fit_font(draw, text, max_width, start_size, path=FONT_BOLD, floor=12):
    """从 start_size 往下缩，直到文字塞进 max_width。"""
    size = start_size
    while size > floor:
        candidate = font(path, size)
        if draw.textlength(text, font=candidate) <= max_width:
            return candidate
        size -= 1
    return font(path, floor)


def vertical_gradient(width, height, top, bottom):
    image = Image.new("RGB", (width, height), top)
    draw = ImageDraw.Draw(image)
    for y in range(height):
        t = y / max(1, height - 1)
        draw.line(
            [(0, y), (width, y)],
            fill=tuple(round(top[i] + (bottom[i] - top[i]) * t) for i in range(3)),
        )
    return image


def record_mark(size, ring=True):
    """圆角方块 + 录制圆点 + 一圈细环，和程序里的"录制"图标同一套语言。"""
    image = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    draw = ImageDraw.Draw(image)
    radius = round(size * 0.24)
    draw.rounded_rectangle([0, 0, size - 1, size - 1], radius=radius, fill=PANEL + (255,))
    draw.rounded_rectangle(
        [0, 0, size - 1, size - 1],
        radius=radius,
        outline=(255, 255, 255, 28),
        width=max(1, round(size * 0.012)),
    )

    center = size / 2
    dot = size * 0.21
    draw.ellipse([center - dot, center - dot, center + dot, center + dot], fill=ACCENT + (255,))
    if ring:
        ring_out = size * 0.34
        draw.ellipse(
            [center - ring_out, center - ring_out, center + ring_out, center + ring_out],
            outline=TEXT + (70,),
            width=max(1, round(size * 0.03)),
        )
    return image


def welcome_bitmap(out_dir):
    """欢迎/完成页左侧竖幅：只要品牌名与一句说明，不堆功能清单。"""
    width, height = 164 * SCALE, 314 * SCALE
    image = vertical_gradient(width, height, INK_TOP, INK)
    draw = ImageDraw.Draw(image)

    # 右下角一圈很淡的光晕，避免整块纯色看着空。
    draw.ellipse(
        [round(width * 0.18), round(height * 0.62), round(width * 1.45), round(height * 1.38)],
        fill=(33, 38, 48),
    )

    pad = 20 * SCALE
    usable = width - pad * 2

    mark_size = 76 * SCALE
    mark = record_mark(mark_size)
    image.paste(mark, (pad, 52 * SCALE), mark)

    title = fit_font(draw, "wpsrecorder", usable, 26 * SCALE)
    draw.text((pad, 150 * SCALE), "wpsrecorder", font=title, fill=TEXT)

    draw.rectangle(
        [pad, 190 * SCALE, pad + 30 * SCALE, 190 * SCALE + 3 * SCALE],
        fill=ACCENT,
    )

    subtitle = font(FONT_REGULAR, 12 * SCALE)
    draw.text((pad, 206 * SCALE), "屏幕录制工具", font=subtitle, fill=TEXT)
    draw.text((pad, 228 * SCALE), "Windows 安装程序", font=subtitle, fill=MUTED)

    path = os.path.join(out_dir, "welcome.bmp")
    image.save(path, "BMP", bits=24)
    return path


def icon(out_dir):
    sizes = [16, 24, 32, 48, 64, 128, 256]
    images = [record_mark(size, ring=size >= 32) for size in sizes]
    path = os.path.join(out_dir, "wpsrecorder.ico")
    # 256 那张存 ICO，其余尺寸一并写进去；Explorer 各视图按需取用。
    images[-1].save(path, format="ICO", sizes=[(s, s) for s in sizes])
    return path


def main():
    out_dir = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_OUT_DIR
    os.makedirs(out_dir, exist_ok=True)
    for path in (welcome_bitmap(out_dir), icon(out_dir)):
        print(f"{os.path.normpath(path)}  {os.path.getsize(path)} B")


if __name__ == "__main__":
    main()
