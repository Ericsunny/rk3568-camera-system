# 历史实验，不代表当前架构

#68 的 [C++ 入口](../src/recorder/main.cpp) 管理媒体资源，[录像主循环](../src/recorder/evrec.c) 处理采集与事件，[检测进程](../src/detect/worker.c) 返回结果，[RTSP 分发](../src/preview/rtsp_hub.c) 处理预览。在仓库根目录运行 `make entrance-next` 构建现役服务，程序与配置清单在 `build/entrance-next/`。默认 `make` 也使用这一套源码。

## 如何查找早期实现

下表中的命令从仓库根目录执行。历史程序与当前服务需要各自匹配的 SDK、模型和运行配置。构建不会安装服务。

| 历史实现 | 保留用途 | 独立入口 |
| --- | --- | --- |
| [evrec](tools/evrec.c) 和 [RTSP hub](tools/rtsp_hub.c) | #62 录像、检测、写队列与网络预览 | `make entrance` 构建历史服务，`make evrec` 只构建录像器 |
| [camd](tools/camd.c) | 采集队列、多消费者与 RKNN 输入实验 | `make camd` |
| [Shell 启动器](tools/run_camera_demo.sh) | 早期 [媒体图解析](tools/resolve_camera.py)、[Python 监督器](tools/camera_service.py)与 [MP4 封装](tools/h264_to_mp4.py) | 使用仓库根目录的 `evrec` 和 `config/` |
| [mini3a](mini3a/README.md) | 简化的 AE、AWB 与 ISP 参数控制，配有 [A/B 脚本](tools/ab/) 和 [白平衡对照](tools/ab_awb.py) | `make -C legacy/mini3a BSP_UAPI=/path/to/kernel/include/uapi` |
| [zerocopy](zerocopy/README.md) | V4L2、DMA-BUF、RGA 和 RKNN 的分段实验 | `make -C legacy/zerocopy` |
| [静态 HDR 演示](tools/hdr_demo.c) | 多档曝光图像融合及 [离线计算](tools/hdr_fuse.py) | `make hdr_demo` |

`make apps` 保留原来的七个程序，`make legacy` 另外构建静态 HDR 演示。这些产物位于仓库根目录。mini3a 和 zerocopy 各用自己的 Makefile。mini3a、曝光融合及对照脚本会操作相机、曝光或 3A，不能和现役服务同时控制设备。

## 版本与复现

早期 `tools/evrec.c` 和 `tools/rtsp_hub.c` 通过 `ENTRANCE_NEXT` 选择两套实现。这里保留旧分支，现役代码已拆入 `src/`。两套程序共用部分头文件、配置和 C++ 启动器。对照测试仍会读取旧解码器与 Python 媒体图解析器。早期报告中的路径和行号请按报告对应提交查阅，设备上的绝对路径保持原样。
