# 效果插件示例

把这里的文件（或你自己写的）拷进效果目录，Open 方式即可：

```bash
# Linux
mkdir -p ~/.config/obs-studio/plugin_config/obs-prproj-source/fx
cp examples/fx/*.py ~/.config/obs-studio/plugin_config/obs-prproj-source/fx/
chmod 755 ~/.config/obs-studio/plugin_config/obs-prproj-source/fx/*.py
# 或者直接指一个目录，不改默认路径
export APOE_FX_DIR=$PWD/examples/fx
```

# 协议（就三条）

1. **自描述**（可选）：`prog --apoe-probe` 往 stdout 打一行 JSON 后退出 0
   ```json
   {"api":1,"name":"反色","version":"1.0","desc":"RGB 取补",
    "params":[{"key":"gain","label":"强度","default":"1.0"}]}
   ```
2. **逐帧**：从 stdin 读 `W*H*4` 字节 RGBA8（自上而下，每像素 R,G,B,A），处理完往 stdout 写**同样长度**的一帧，然后 `flush`。
3. **尺寸从哪来**：命令行 `--w W --h H --fps F`，同时也放在环境变量 `APOE_FX_W/APOE_FX_H/APOE_FX_FPS/APOE_FX_FMT` 里；参数以 `APOE_PARAM_<key>` 给出。

规矩：
- **stdout 只放帧数据**，日志全部走 stderr（否则帧会错位）。
- 读不满一帧就循环补齐（管道会分包），读到 EOF 就退出。
- 一个进程一直跑，别每帧重启（重启开销是几十毫秒）。

# 用 C 写一个最小的

```c
#include <unistd.h>
#include <stdlib.h>
int main(int argc,char**argv){
    int w=atoi(getenv("APOE_FX_W")), h=atoi(getenv("APOE_FX_H")), n=w*h*4;
    unsigned char*b=malloc(n);
    for(;;){
        int got=0;
        while(got<n){ int r=read(0,b+got,n-got); if(r<=0) return 0; got+=r; }
        for(int i=0;i<n;i+=4){b[i]^=0xff;b[i+1]^=0xff;b[i+2]^=0xff;}
        if(write(1,b,n)!=n) return 0;
    }
}
```
