"""生成"关键帧 / 运动 / 透明度 / 时间重映射"验证工程。

画布 640x360 @ 30fps，6 秒，素材是一个带时间码的测试图案（anim.mp4）。

    V1  图案 0 ─────────── 6s
        位置 (0.25,0.5) →(5s) (0.75,0.5)
        缩放 50% →(5s) 100%
        旋转 0° →(5s) 30°
        不透明度 100% →(2.5s) 40% →(5s) 100%
    V2  图案 0 ─────────── 6s      位置中心 / 缩放 25%
        时间重映射：0s→源 0s，6s→源 3s（2 倍速）

用法：python3 tests/make_anim_fixture.py /tmp/anim_fixture
"""

import os
import subprocess
import sys

TICKS = 254016000000

# 时间码字体：找不到就不加 drawtext，工程结构照旧（--state 不需要素材）
_FONT_CANDIDATES = [
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
    "/data/data/com.termux/files/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
    "/system/fonts/Roboto-Bold.ttf",
]


def find_font():
    for p in _FONT_CANDIDATES:
        if os.path.exists(p):
            return p
    return None


FONT = find_font()


def tick(sec):
    return int(round(sec * TICKS))


def sh(cmd):
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def make_media(out_dir):
    """有 ffmpeg 就生成带时间码的素材；没有就跳过（求值验证不依赖素材文件）。"""
    mp4 = os.path.join(out_dir, "anim.mp4")
    if os.path.exists(mp4):
        return mp4
    try:
        cmd = ["ffmpeg", "-y", "-f", "lavfi", "-i", "testsrc2=s=640x360:r=30:d=6"]
        if FONT:
            cmd += ["-vf",
                    "drawtext=fontfile=%s:text='%%{pts\\:hms}':fontsize=44:fontcolor=white:"
                    "box=1:boxcolor=black@0.65:x=24:y=24" % FONT]
        cmd += ["-c:v", "libx264", "-pix_fmt", "yuv420p", "-crf", "20", mp4]
        sh(cmd)
        return mp4
    except (OSError, subprocess.CalledProcessError) as e:
        print("跳过素材生成（%s），只输出工程文件" % type(e).__name__)
        return None


def kf(when_sec, value):
    return "    <Keyframe><When>%d</When><Value>%s</Value></Keyframe>\n" % (tick(when_sec), value)


def point_param(oid, keys, start_value):
    s = '  <PointComponentParam ObjectID="%d">\n    <StartKeyframe>%s</StartKeyframe>\n' % (oid, start_value)
    for w, v in keys:
        s += kf(w, v)
    return s + "  </PointComponentParam>\n"


def video_param(oid, keys, start_value):
    s = '  <VideoComponentParam ObjectID="%d">\n    <StartKeyframe>%s</StartKeyframe>\n' % (oid, start_value)
    for w, v in keys:
        s += kf(w, v)
    return s + "  </VideoComponentParam>\n"


def clip_block(oid, start, end, in_pt, sub, master, vclip, src, media, chain):
    return """
  <VideoClipTrackItem ObjectID="{oid}">
    <TrackItem>
      <Start>{start}</Start><End>{end}</End>
      <InPoint>{inp}</InPoint><OutPoint>{end}</OutPoint>
      <SubClip ObjectRef="{sub}"/>
    </TrackItem>
    <Components ObjectRef="{chain}"/>
  </VideoClipTrackItem>
  <SubClip ObjectID="{sub}"><MasterClip ObjectRef="{master}"/></SubClip>
  <MasterClip ObjectID="{master}"><Clips><Clip ObjectRef="{vclip}"/></Clips></MasterClip>
  <VideoClip ObjectID="{vclip}"><Source ObjectRef="{src}"/></VideoClip>
  <VideoMediaSource ObjectID="{src}"><Media ObjectURef="{media}"/></VideoMediaSource>
""".format(oid=oid, start=tick(start), end=tick(end), inp=tick(in_pt),
           sub=sub, master=master, vclip=vclip, src=src, media=media, chain=chain)


def make_project(out_dir, media_path):
    path = os.path.join(out_dir, "anim.prproj")

    # ── V1：Motion(position/scale/rotation) + Opacity，全部带关键帧
    v1 = clip_block(10, 0, 6, 0, 20, 21, 22, 23, 30, 60)
    v1 += """
  <VideoComponentChain ObjectID="60">
    <Component ObjectRef="61"/>
    <Component ObjectRef="71"/>
  </VideoComponentChain>
  <VideoFilterComponent ObjectID="61">
    <MatchName>AE.ADBE Motion</MatchName>
    <Params>
      <Param Index="0" ObjectRef="62"/>
      <Param Index="1" ObjectRef="63"/>
      <Param Index="4" ObjectRef="65"/>
    </Params>
  </VideoFilterComponent>
  <VideoFilterComponent ObjectID="71">
    <MatchName>AE.ADBE Opacity</MatchName>
    <Params><Param Index="0" ObjectRef="72"/></Params>
  </VideoFilterComponent>
"""
    v1 += point_param(62, [(0, "0,0.25,0.5"), (5, "0,0.75,0.5")], "0,0.25:0.5")
    v1 += video_param(63, [(0, "0,50"), (5, "0,100")], "0,50")
    v1 += video_param(65, [(0, "0,0"), (5, "0,30")], "0,0")
    v1 += video_param(72, [(0, "0,100"), (2.5, "0,40"), (5, "0,100")], "0,100")

    # ── V2：Motion(静态) + Time Remapping（0→0s，6→3s）
    v2 = clip_block(11, 0, 6, 0, 40, 41, 42, 43, 31, 80)
    v2 += """
  <VideoComponentChain ObjectID="80">
    <Component ObjectRef="81"/>
    <Component ObjectRef="91"/>
  </VideoComponentChain>
  <VideoFilterComponent ObjectID="81">
    <MatchName>AE.ADBE Motion</MatchName>
    <Params>
      <Param Index="0" ObjectRef="82"/>
      <Param Index="1" ObjectRef="83"/>
    </Params>
  </VideoFilterComponent>
  <VideoFilterComponent ObjectID="91">
    <MatchName>AE.ADBE Time Remapping</MatchName>
    <Params><Param Index="0" ObjectRef="92"/></Params>
  </VideoFilterComponent>
"""
    v2 += point_param(82, [], "0,0.5:0.5")
    v2 += video_param(83, [], "0,25")
    # 值写成 tick（源时间），验证 values_are_ticks 换算
    v2 += video_param(92, [(0, "0,0"), (6, "0,%d" % tick(3))], "0,0")

    xml = """<?xml version="1.0" encoding="UTF-8"?>
<PremiereData Version="3">
  <Sequence ObjectID="1">
    <VideoTrackGroup ObjectRef="2"/>
  </Sequence>
  <VideoTrackGroup ObjectID="2">
    <FrameRect>0,0,640,360</FrameRect>
    <FrameRate>30</FrameRate>
    <VideoTrack ObjectRef="3"/>
    <VideoTrack ObjectRef="4"/>
  </VideoTrackGroup>
  <VideoTrack ObjectID="3"><TrackItems><TrackItem ObjectRef="10"/></TrackItems></VideoTrack>
  <VideoTrack ObjectID="4"><TrackItems><TrackItem ObjectRef="11"/></TrackItems></VideoTrack>
{v1}{v2}
  <Media ObjectUID="30">
    <ActualMediaFilePath>{media}</ActualMediaFilePath>
    <VideoStream><FrameRect>0,0,640,360</FrameRect></VideoStream>
  </Media>
  <Media ObjectUID="31">
    <ActualMediaFilePath>{media}</ActualMediaFilePath>
    <VideoStream><FrameRect>0,0,640,360</FrameRect></VideoStream>
  </Media>
</PremiereData>
""".format(v1=v1, v2=v2, media=media_path)

    with open(path, "w", encoding="utf-8") as f:
        f.write(xml)
    return path


if __name__ == "__main__":
    out = sys.argv[1] if len(sys.argv) > 1 else "/tmp/anim_fixture"
    os.makedirs(out, exist_ok=True)
    media = make_media(out)
    proj = make_project(out, media)
    print("fixture:", proj)
    print("media  :", media)
