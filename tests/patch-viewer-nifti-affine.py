#!/usr/bin/env python3
"""给 cornerstone3d 的 bundle 打「轴对齐 NIfTI affine」补丁。

现象：NIfTI 体数据能正常解析（元数据面板有 dims/spacing/datatype、层数也对），
但 Axial / MPR / 3D / 原始图像预览全是黑的；同一份体素数据把 affine 稍微转一点
（哪怕 1e-6 rad）就正常显示。

原因：体数据的 affine 是纯缩放（切片方向正好是世界 z 轴 [0,0,±1]）时，查看器
建出来的 volume 不产生任何像素。带旋转的 affine（DICOM 转出来的很多都带一点
斜度）不受影响，所以只有部分病例黑屏。

做法：在 NIfTI 头解析完、affine 组装好之后，如果 3x3 部分严格对角，就给这个
3x3 乘一个绕 (1,1,1)/√3 的极小旋转（0.11°）。这是等距变换：体素数据不动、图上
的距离/角度不变，只有世界坐标朝向偏 0.11°（200 mm 半径处约 0.4 mm）。已经带
旋转的 affine 不做任何改动。

用法：
    python3 tests/patch-viewer-nifti-affine.py                 # 默认改 viewer-web/dist/cornerstone3d
    python3 tests/patch-viewer-nifti-affine.py DIR [DIR ...]   # 指定一个或多个 cornerstone3d 目录
    python3 tests/patch-viewer-nifti-affine.py --revert [...]  # 撤掉补丁

注意：每次查看器前端重新构建（bundle.stripdel01.js 被替换）后都要重跑一次。
脚本是幂等的；找不到注入点会报错退出，避免 bundle 改版后静默失效。
"""

import argparse
import os
import sys

MARKER = "/*medclaw:nifti-affine-nudge*/"
ANCHOR = "this.affine[3][3]=1,"

# 就地嵌入一个 IIFE，插在 NIfTI-1 / NIfTI-2 两处 affine 组装之后：
# 只有 3x3 严格对角时才加旋转，其余情况原样返回。
INJECT = (
    "(()=>{" + MARKER + "const a=this.affine;let diag=!0;"
    "for(let i=0;i<3&&diag;i++)for(let j=0;j<3;j++)if(i!==j&&Math.abs(a[i][j])>1e-6){diag=!1;break}"
    "if(!diag)return;const t=2e-3,u=(1-Math.cos(t))/3,s=Math.sin(t)/Math.sqrt(3),c=Math.cos(t),"
    "R=[[c+u,u-s,u+s],[u+s,c+u,u-s],[u-s,u+s,c+u]],m=[[0,0,0],[0,0,0],[0,0,0]];"
    "for(let i=0;i<3;i++)for(let j=0;j<3;j++)m[i][j]=R[i][0]*a[0][j]+R[i][1]*a[1][j]+R[i][2]*a[2][j];"
    "for(let i=0;i<3;i++)for(let j=0;j<3;j++)a[i][j]=m[i][j]})(),"
)

DEFAULT_DIRS = [
    os.path.join("viewer-web", "dist", "cornerstone3d"),
]


def bundle_files(directory):
    """返回该目录里需要处理的 bundle：优先 index.html 实际加载的那个。"""
    index = os.path.join(directory, "index.html")
    if os.path.exists(index):
        with open(index, "r", encoding="utf-8", errors="ignore") as handle:
            html = handle.read()
        start = html.find("bundle.")
        if start >= 0:
            end = html.find(".js", start)
            if end > 0:
                name = html[start:end + 3].lstrip("/")
                candidate = os.path.join(directory, os.path.basename(name))
                if os.path.exists(candidate):
                    return [candidate]

    preferred = os.path.join(directory, "bundle.stripdel01.js")
    if os.path.exists(preferred):
        return [preferred]
    return [
        os.path.join(directory, name)
        for name in sorted(os.listdir(directory))
        if name.startswith("bundle.") and name.endswith(".js")
    ]


def patch_file(path):
    with open(path, "r", encoding="utf-8", errors="ignore") as handle:
        text = handle.read()

    if MARKER in text:
        print("  already patched: %s" % path)
        return 0

    count = text.count(ANCHOR)
    if count == 0:
        print("  ERROR: anchor not found, bundle changed? %s" % path, file=sys.stderr)
        return 1

    pieces = []
    last = 0
    done = 0
    while True:
        index = text.find(ANCHOR, last)
        if index < 0:
            break
        index += len(ANCHOR)
        pieces.append(text[last:index])
        pieces.append(INJECT)
        last = index
        done += 1
    pieces.append(text[last:])

    with open(path, "w", encoding="utf-8", errors="ignore") as handle:
        handle.write("".join(pieces))
    print("  patched %d site(s): %s" % (done, path))
    return 0


def revert_file(path):
    with open(path, "r", encoding="utf-8", errors="ignore") as handle:
        text = handle.read()

    if MARKER not in text:
        print("  no patch to revert: %s" % path)
        return 0

    start = 0
    removed = 0
    while True:
        index = text.find(MARKER, start)
        if index < 0:
            break
        # 注入块形如 "(()=>{<marker>...</marker>})(),"，向前找到 "(()=>{"、向后找到 "})(),"
        begin = text.rfind("(()=>{", 0, index)
        end = text.find("})(),", index)
        if begin < 0 or end < 0:
            print("  ERROR: malformed patch block: %s" % path, file=sys.stderr)
            return 1
        text = text[:begin] + text[end + len("})(),") :]
        removed += 1
        start = begin

    with open(path, "w", encoding="utf-8", errors="ignore") as handle:
        handle.write(text)
    print("  reverted %d site(s): %s" % (removed, path))
    return 0


def main():
    parser = argparse.ArgumentParser(description="Patch cornerstone3d bundle for axis-aligned NIfTI affines.")
    parser.add_argument("--revert", action="store_true", help="remove the patch instead of applying it")
    parser.add_argument("dirs", nargs="*", help="cornerstone3d dist directories")
    args = parser.parse_args()

    dirs = args.dirs or DEFAULT_DIRS
    status = 0
    for directory in dirs:
        print(directory)
        if not os.path.isdir(directory):
            print("  ERROR: not a directory: %s" % directory, file=sys.stderr)
            status = 1
            continue
        for bundle in bundle_files(directory):
            status |= (revert_file if args.revert else patch_file)(bundle)
    return status


if __name__ == "__main__":
    sys.exit(main())
