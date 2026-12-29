# unikraft-fast-http

一个实验：把 HTTP 接口直接写进 [Unikraft](https://unikraft.org)（只装一个程序的极小操作系统）的网络层，只用一个 CPU 核，能不能达到 nginx 的 2 倍速度？

测试用的接口很简单：给一个编码或名称，从内存里查出一条记录，返回 JSON。例子用的是药品目录。

动手前先定好标准：按编码查、按名称查，**两项都到 2 倍才算赢。结论：没到。**

| 每秒查询数，答案预先压缩 | 按编码查 | 按名称查 |
|---|---|---|
| Unikraft | 43.4 万 | 43.2 万 |
| Linux io_uring，开着 CPU 漏洞防护 | 35.1 万 | 34.4 万 |
| nginx，开着漏洞防护（Linux 默认） | 18.4 万 | 17.5 万 |
| **Unikraft / nginx（实测）** | 2.36 | 2.47 |
| nginx，关掉漏洞防护（**估算**） | 约 24.7 万 | 约 23.4 万 |
| **Unikraft / nginx（估算）** | **约 1.76** | **约 1.84** |

- 一开始以为赢了，后来才发现对手开着漏洞防护、Unikraft 里没有。用 Linux 虚拟机补测，关掉防护能让 nginx 快 34%，按这个比例估算就不到 2 倍。主机没有重启实测过。
- 不预先压缩时，对手开着防护也只赢一项：2.29 倍和 1.82 倍。
- 同样写法的程序放在普通 Linux 上，也接近 nginx 的 2 倍；关掉防护后估计会超过 Unikraft。它的内存还不到 Unikraft 的一半。**提速大半来自专门写的程序和预先算好的答案。**
- 直接把 nginx 搬进 Unikraft 反而更慢。
- **只在一台机器、虚拟网卡上测过，不要用于生产。**

条件、完整数字和局限见 [RESULTS.md](RESULTS.md)，来龙去脉见[文章](article/unikraft-vs-linux.md)。

## 目录
- `patches/`：对 Unikraft 和 lwIP 的修改，[逐个说明](patches/README.md)。
- `drivers/igb/`：Intel igb 系列（82576 / I210 / I211）网卡驱动。只在 QEMU 模拟网卡上跑通过，速度测试没有用到。
- `service/`：查询服务。`drughttp.c`（Unikraft）和 `uringdrug.c`（Linux io_uring）共用 `drug.h`；`nginx-*.conf` 是对照组；`gen.py` 生成三方共用的数据。
- `build/`：取源码、打补丁、编译。
- `bench/`：压测和检查。
- `sample/`：编造的示例数据。真实药品数据不在仓库里。

## 编译
需要 Docker。

```sh
# 1. 编译环境：从 https://github.com/unikraft/kraftkit/releases/tag/v0.13.1
#    下载 kraft_0.13.1_linux_amd64.tar.gz，存成 build/kraft.tar.gz
docker build -t fast-http-build:1 build
# 2. 取固定版本的上游源码并打补丁；准备 nginx 根目录
build/fetch.sh
build/rootfs.sh
# 3. 编译，输出 build/out/kernel（IGB=1 build/build.sh 编带 igb 驱动的版本）
build/build.sh
# 编译时会从 GitHub 下载 lwIP。卡住的话，自己下载 fork-lwip 的 UNIKRAFT-2_1_x.zip，再用 LWIP_ZIP=文件路径 build/build.sh
```

## 运行
需要 x86-64 Linux 主机、KVM、Python 3、gcc（能静态链接）、内核 6.6 以上（io_uring 版用到较新的功能；测试用的是 6.8）。
脚本把 CPU 4、5 当成同一个物理核给服务，CPU 8～15 给压测工具；其他布局要改 `bench/lab.sh` 和 nginx 配置。

```sh
docker build -t fast-http-bench:1 bench
python3 sample/make_db.py data     # 示例数据；用自己的数据时，接口见 sample/query.py
bench/prepare.sh data
bench/check.sh unikraft            # 功能检查，也可以是 iouring、nginx、vm2-nginx-off 等
FAVOR=1 bench/run.sh               # 压测，偏袒 Linux
FAVOR=0 bench/run.sh               # 压测，各付各的
# Linux 虚拟机对照组，内核漏洞防护开 / 关（on / off）
SYS="vm2-nginx-off vm2-nginx-on vm2-iouring-off vm2-iouring-on" bench/run.sh
bench/check.sh unikraft soak 70    # 低负载稳定性测试 70 分钟
bench/check.sh unikraft idle 310   # 闲置 310 秒后恢复
```

压测在断网的容器里进行，不接触局域网。它会短时跑满多个核；CPU 到 75°C（`MAXT`）时看门狗会停掉容器。
容器需要 `NET_ADMIN`、`SYS_ADMIN` 等权限，并关掉 seccomp 和 AppArmor，请只在自己的测试机上跑。
示例数据比真实数据小得多，跑出来的速度不能和 RESULTS.md 比。

解析器测试：

```sh
gcc -O1 -g -fsanitize=address,undefined -Iservice -o /tmp/fuzz bench/fuzz.c && /tmp/fuzz data/drug.bin 1000000
python3 bench/aetest.py
```

## 整理后验证了什么
这份代码是从实验仓库整理出来的，改过文件名、路径和测试网段，脚本也合并过。整理后：
- 补丁能打到上述上游版本上，内核能编译；和正式测试用的内核相比，全部函数的指令相同（忽略地址）。
- `gen.py` 用真实数据生成的文件，和正式测试用的逐字节相同。
- 12-28 按上面的步骤从零走了一遍：取源码、做镜像、编译、启动、检查、短测，全部通过；检查过 Unikraft、io_uring、nginx 和 Linux 虚拟机对照组，还跑了 1 分钟低负载和闲置 10 秒。第三轮正式测试用的就是这样编出来的内核和这套脚本。
- **没有做**：没有用整理后的版本重跑 70 分钟稳定性测试，也没有在第二台机器上试过。
- Ubuntu 6.8.0-163 内核不让程序注册 io_uring 的共享缓冲环，io_uring 版在上面起不来；6.8.0-124 可以。

## 来源和许可
- 建立在 [Unikraft](https://github.com/unikraft/unikraft)、[lib-lwip](https://github.com/unikraft/lib-lwip)、[lwIP](https://github.com/unikraft/fork-lwip) 之上；补丁里带有这些项目的上下文代码，它们以 BSD 类许可发布，以上游声明为准。
- nginx 的编译配置和根目录配方来自 [unikraft/catalog](https://github.com/unikraft/catalog)。它没有声明许可证，所以本仓库不放原文件：`build/fetch.sh` 会下载固定版本，再打上 `patches/catalog/` 里的改动。
- `drivers/igb/igb.c` 按 Intel 82576 / I210 的寄存器定义编写，初始化顺序和中断寄存器的选择参考了 Linux igb 驱动的做法；和 Linux、DPDK、FreeBSD、QEMU、iPXE 的对应源码做过文本比对，没有发现成段相同的代码。
- 本仓库自己的内容用 [BSD-3-Clause](LICENSE) 许可。`patches/` 里属于上游项目的上下文代码，仍按上游的许可和版权声明。

方向和取舍由作者决定，代码、测试脚本和文档主要由 AI 编写。
