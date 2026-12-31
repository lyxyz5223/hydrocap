"""生成安装包的图形资源：欢迎页位图与程序图标。

为什么要自己画：安装向导默认的占位图与项目品牌不一致，在 150% 缩放的
机器上一拉伸就更糊。这里按 2 倍像素出图——同样的位图，缩小比放大清晰，100% 与 150% 屏上都清楚。

所有尺寸都写成"设计单位"，实际像素乘以 SCALE；文字用 textlength 实测宽度后自动缩字号，
避免把标题顶出画布。

产出分两处，性质不同：

  * `<仓库>/assets/`（**入库**）—— 程序图标：`hydrocapappicon.ico` 编进 exe 的图标资源
    （`assets/hydrocapappicon.rc` 引用它），`hydrocapappicon.png` 给 Qt 当窗口图标用。
    这两个文件是构建的输入，必须跟着仓库走，不能哪台机器上现生成。
  * `<仓库>/pack/work/assets/`（中间物，`.gitignore` 里）—— 安装向导的欢迎页竖幅。

用法：python scripts/make_assets.py [中间物目录] [程序图标目录]
两种目录都可以单独覆盖，默认即上面的路径。
"""

import os
import sys

from PIL import Image, ImageDraw, ImageFont

SCALE = 2
_REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_OUT_DIR = os.path.join(_REPO_ROOT, "pack", "work", "assets")
DEFAULT_APP_DIR = os.path.join(_REPO_ROOT, "assets")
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


SUPERSAMPLE = 4


def record_mark(size, ring=True):
    """圆角方块 + 录制圆点 + 一圈细环，和程序里的"录制"图标同一套语言。

    按 `SUPERSAMPLE` 倍画，再用 LANCZOS 缩回目标尺寸。PIL 的 `ellipse` /
    `rounded_rectangle` 是硬边填充、没有抗锯齿：直接按 16/24/32 画时圆的边缘是整像素
    台阶，红点看着像"没跟圆环对中"——位置本来是对的，只是小尺寸下台阶只落在圆的
    某一侧。超采样后边缘是渐变的，三五像素的图标也圆得住。
    """
    px = size * SUPERSAMPLE
    image = Image.new("RGBA", (px, px), (0, 0, 0, 0))
    draw = ImageDraw.Draw(image)
    radius = round(px * 0.24)
    draw.rounded_rectangle([0, 0, px - 1, px - 1], radius=radius, fill=PANEL + (255,))
    draw.rounded_rectangle(
        [0, 0, px - 1, px - 1],
        radius=radius,
        outline=(255, 255, 255, 28),
        width=max(SUPERSAMPLE, round(px * 0.012)),
    )

    center = px / 2
    dot = px * 0.21
    draw.ellipse([center - dot, center - dot, center + dot, center + dot], fill=ACCENT + (255,))
    if ring:
        ring_out = px * 0.34
        draw.ellipse(
            [center - ring_out, center - ring_out, center + ring_out, center + ring_out],
            outline=TEXT + (70,),
            width=max(SUPERSAMPLE, round(px * 0.03)),
        )
    return image.resize((size, size), Image.LANCZOS)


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

    title = fit_font(draw, "hydrocap", usable, 26 * SCALE)
    draw.text((pad, 150 * SCALE), "hydrocap", font=title, fill=TEXT)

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


def write_ico(path, sizes):
    """把每一档各自画好再塞进同一个 ICO。

    不能让 Pillow 拿 256 那张去缩其余档：它缩的是"已经缩过一次"的成品，而小尺寸本来就
    该少画一点（16/24 不画圆环——环宽会掉到 1 像素，看着像脏点）。`append_images`
    把每一档的原图交进去，Pillow 按尺寸一一对上，就不再做二次缩放。
    """
    images = [record_mark(size, ring=size >= 32) for size in sizes]
    images[-1].save(
        path,
        format="ICO",
        sizes=[(size, size) for size in sizes],
        append_images=images[:-1],
    )
    return path


def installer_icon(out_dir):
    """安装向导用的图标：窗口图标与快捷方式图标都取它。"""
    return write_ico(
        os.path.join(out_dir, "hydrocap.ico"), [16, 24, 32, 48, 64, 128, 256]
    )


def app_icon(out_dir):
    """程序自己的图标：ICO 编进 exe（任务栏/Alt-Tab/资源管理器），PNG 给窗口用。

    和安装向导那份分开是有意的：`scripts\hydrocap.iss` 的 `SetupIconFile` 只读
    `pack\work\assets\hydrocap.ico`，改它会牵动打包脚本；exe 的图标资源与 Qt 的窗口图标则是**构建输入**，必须入库。
    两份画的是同一个 `record_mark`，视觉上不会打架。

    PNG 取 256 单张：Qt 从它按需缩放出各档尺寸（见 `hydrocap::gui::appIcon()`），
    不必在仓库里再放七张位图。
    """
    sizes = [16, 24, 32, 48, 64, 128, 256]
    ico_path = write_ico(os.path.join(out_dir, "hydrocapappicon.ico"), sizes)

    png_path = os.path.join(out_dir, "hydrocapappicon.png")
    record_mark(256).save(png_path, format="PNG", optimize=True)
    return ico_path, png_path


def main():
    out_dir = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_OUT_DIR
    app_dir = sys.argv[2] if len(sys.argv) > 2 else DEFAULT_APP_DIR
    os.makedirs(out_dir, exist_ok=True)
    os.makedirs(app_dir, exist_ok=True)
    paths = [welcome_bitmap(out_dir), installer_icon(out_dir), *app_icon(app_dir)]
    for path in paths:
        print(f"{os.path.normpath(path)}  {os.path.getsize(path)} B")


if __name__ == "__main__":
    main()
