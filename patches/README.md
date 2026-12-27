# 补丁说明

`build/fetch.sh` 会自动按顺序打上。上游版本：

| 目录 | 针对 | 版本 |
|---|---|---|
| `unikraft/` | [unikraft/unikraft](https://github.com/unikraft/unikraft) | `e5997419a966`（0.21.0，staging） |
| `lib-lwip/` | [unikraft/lib-lwip](https://github.com/unikraft/lib-lwip) | `b12245d4a448`（staging） |
| `catalog/` | [unikraft/catalog](https://github.com/unikraft/catalog) 的 nginx 1.25 配方 | `f1029456bf56` |
| `lwip/` | [unikraft/fork-lwip](https://github.com/unikraft/fork-lwip) 的 `UNIKRAFT-2_1_x` 分支 | `bef26c44236a`（lwIP 2.1） |

`lwip/` 里的文件会被复制到 `lib-lwip/patches/`，编译时由它自动打到 lwIP 源码上。lib-lwip 按分支名下载 lwIP，不锁版本；分支以后有更新的话，补丁可能打不上。

## unikraft/
| 补丁 | 解决什么 |
|---|---|
| 0001-epoll-hash-readylist | epoll 每次都扫描全部连接，连接越多越慢；改成按 fd 哈希查找、只处理就绪的。顺带补上一处漏设的字段 |
| 0002-sglist-skip-advise | 每发一个包都要线性查一遍内存区域；改成先查页表，缺页时才走慢路径 |
| 0003-ukalloc-slab | 每次小内存分配都占一整页；2 KB 以下改为从整页里切小块 |
| 0004-virtio-net-tx-wait | 发送队列满时原地空转，和主机转发线程抢 CPU；改成休眠等中断 |
| 0005-netdev-rxq-pending | 新增接口：查询网卡里还有多少包没收，给 lib-lwip 的 0002 用 |
| 0006-virtio-net-tx-batch | 几乎每发一个包就通知主机一次；允许攒一批再通知 |
| 0007-igb-hook | 把 `drivers/igb/` 接入编译系统，默认不启用 |

## lib-lwip/
| 补丁 | 解决什么 |
|---|---|
| 0001-acceptmbox-4096 | 等待接受的连接只能排 256 个，突发连接被拒；放大到 4096 |
| 0002-rx-backlog-yield | 协作式调度下，忙碌的应用不让出 CPU，收包被饿死；收包积压过半时主动让出 |
| 0003-small-recvmbox | 每个 socket 的接收邮箱占 8 KB；缩到 64 项 |
| 0004-listen-backlog | 配合 lwip/0016：队列满时不再接受新握手，而不是断开已建立的连接 |
| 0005-rx-copybreak | 每个收到的小包占一整页；小包改为拷贝到小缓冲区 |
| 0006-service-hook | 在 lwIP 线程里启动药品查询服务（`service/drughttp.c`） |
| 0007-offload-zero-copy | 校验和、大包切分交给网卡；固定数据不拷贝。配合 lwip/0017 |
| 0008-tx-batch-arp-queue | 处理完一批请求再通知主机；地址记录过期时最多暂存 256 个包（原为 3 个），避免闲置后头几个请求慢一两秒。配合 lwip/0018 |

## lwip/
| 补丁 | 解决什么 |
|---|---|
| 0011-tcp-active-pcb-hash | 用链表逐个查找连接；改成哈希表 |
| 0015-alloc-socket-cursor | 每次新建 socket 都从头扫描；改成从上次的位置接着找 |
| 0016-listen-backlog-u16 | 等待队列长度最多 255；放宽到 16 位 |
| 0017-tso-initial-window | 固定数据按大包整块发送；初始发送窗口改为 10 个包（RFC 6928） |
| 0018-tx-batch | 标出「正在处理一批收到的包」，配合攒批通知 |

前 5 类（epoll、内存、队列、哈希、让出）主要是为 nginx 上万连接做的；药品查询测试用的内核包含上面全部补丁（0007-igb-hook 除外）。
这些补丁是为这个实验写的，没有提交上游，也没有覆盖 Unikraft 的全部配置（例如只考虑了 IPv4 和单核）。

## catalog/
| 补丁 | 解决什么 |
|---|---|
| 0001-nginx-recipe | 源码换成本地打好补丁的版本，放大连接数上限，关掉断言 |
