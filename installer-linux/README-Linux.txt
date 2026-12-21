APOE —— Adobe Premiere OBS Edition（Linux x86_64）
==================================================

安装
  1) 解压：tar xzf APOE-1.1.0-linux-x86_64.tar.gz
  2) 进目录执行：./install.sh
     （或手动把 obs-prproj-source/ 整个拷到 <OBS安装目录>/plugins/ 下）
  3) 重启 OBS

使用
  来源 → + → 「Premiere 时间轴（APOE）」→ 选 .prproj
  · 素材根目录：工程里记的是 Windows 路径，找不到时按文件名到这个目录找
  · 输出画布：留空用工程画布，也可填 1920x1080 覆盖
  · 属性里有「重新载入工程 / 从头播放 / 暂停继续」

依赖
  ffmpeg 必须在 PATH 里（插件用子进程解码素材，不链接 libav）：
    sudo apt install ffmpeg

命令行校验（不装 OBS 也能看解析对不对）
  ./prproj_render 工程.prproj --list
  ./prproj_render 工程.prproj -t 3.2 -o out.png
  ./prproj_render 工程.prproj --audio out.wav
