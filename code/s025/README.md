# Show me the code --- S025.PCIe(9) blk/rng msi-x 驱动

## 开发环境

不清楚如何搭建开发环境的朋友，请参看 S000 - 开发环境搭建：

https://www.bilibili.com/video/BV1Xm4y1V757/



## 代码仓库

github 和 gitee 双平台同步更新！

https://gitee.com/oldawei/show_me_the_code

https://github.com/oldawei/show_me_the_code



## 免责声明

切勿用于生产环境！

因使用不当造成的任何损失，本人概不担责！

本项目中的代码，只做学习使用，没有经过严格测试，不保证结果的准确性可靠性！



## 支持 MSI-X 的 virtio 驱动

本期实现了支持 pcie msi-x 中断的 virtio-rng、virtio-blk 驱动



## 演示

1. cd code/s025/

2. make clean

3. make

4. make qemu

5. 退出qemu: 

   **Ctrl** + **a** + **x**



## 验证方法

以下命令都在 `code/s025/` 目录、并且已经配置好 `dev_env.ps1` 中的交叉编译/QEMU 环境（riscv-none-elf-gcc、make、qemu-system-riscv32）的终端中执行。

### 1. 编译

```sh
make clean
make
```

无 warning、无 error，生成 `build/demo.elf` / `build/demo.bin`。

### 2. 运行组合

驱动同时支持 virtio-mmio 和 virtio-pci 两种 transport，并且每种 transport 都支持 split / packed 两种 virtqueue 布局（由是否协商 `VIRTIO_F_RING_PACKED` 决定，驱动自动选择）。

| 场景 | 命令 | 说明 |
|---|---|---|
| PCI + split（默认） | `make qemu` | 使用 tap 网卡 |
| MMIO + split（默认） | `make qemu-mmio` | 使用 tap 网卡 |
| PCI + packed | `make qemu PACKED=1` | 所有设备追加 `,packed=on` |
| MMIO + packed | `make qemu-mmio PACKED=1` | 所有设备追加 `,packed=on` |
| PCI + split（无 tap） | `make qemu-socket` | `-netdev socket,listen=127.0.0.1:12345` |
| MMIO + split（无 tap） | `make qemu-mmio-socket` | 同上 |
| PCI / MMIO + packed（无 tap） | `make qemu-socket PACKED=1` / `make qemu-mmio-socket PACKED=1` | 同上 |

`make qemu` / `make qemu-mmio` 依赖 tap0 网卡；没有 tap 驱动时使用带 `-socket` 后缀的目标即可。`make DEBUG=1` 会打开驱动内部的详细调试日志（切换 DEBUG 值时 Makefile 的 stamp 文件会自动触发重新编译）。

### 3. 判断是否通过

每次运行会先测试 virtio-ring 接口（不依赖设备），然后依次测试 rng、blk、net（MMIO 和 PCI 设备存在时）并打印：

```
virtio-ring interface test passed!
virtio-mmio-rng test passed!
virtio-mmio-blk test passed!
virtio-mmio-net test passed!
virtio-pci-rng test passed!
virtio-pci-blk test passed!
virtio-pci-net test passed!
```

或者对应的 `virtio-pci-*` 版本（只插入了对应 transport 的设备时，另一种 transport 的 init 会打印 `-8` 并跳过，属正常）。

必须同时满足：

- 能看到对应的 `test passed!`；
- 日志中**没有** `timeout`、`failed`、`unexpected id`、`accepted`、`exception`、`mcause` 等失败信息；
- 每个队列初始化时会打印当前使用的 ring 布局，例如：

  ```
  virtio-ring: q0 uses split ring
  virtio-ring: q0 uses packed ring
  ```

  用来确认 packed 模式下确实协商成功（`driver features` 高 32 位为 `0x5`，即 `VIRTIO_F_VERSION_1 | VIRTIO_F_RING_PACKED`；split 模式为 `0x1`）：

  | 设备 | split | packed |
  |---|---|---|
  | rng | `0x0000000100000000` | `0x0000000500000000` |
  | blk | `0x0000000100000200` | `0x0000000500000200` |
  | net | `0x0000000100010020` | `0x0000000500010020` |

说明：测试会故意发送非法请求（非对齐地址、空长度、NULL 数据、超容量、非法网络缓冲等），因此日志里出现下面这些行是**预期的**，不是失败：

```
virtio_blk_rw: invalid addr/len!
virtio_blk_rw: null request or device not ready!
virtio_net_tx: invalid buffer or device not ready!
```

同样，周期性打印的 `mtime: N`、`ipi: 255` 是定时器/软中断测试输出，属正常现象。

### 4. 测试覆盖点

- 特性协商（`VIRTIO_F_VERSION_1`、`VIRTIO_BLK_F_FLUSH`、`VIRTIO_NET_F_MAC/STATUS`、`VIRTIO_F_RING_PACKED`）；
- blk 读写交替使用中断模式和轮询模式（`*_rw` / `*_rw_poll`），每次使用不同扇区偏移和不同数据模式，验证读回的确实是刚写入的扇区；
- rng 读取、net 发送同样交替使用中断/轮询两种完成路径；
- 中断计数器断言：中断模式必须产生完成中断，轮询模式（`VRING_AVAIL_F_NO_INTERRUPT` / packed `driver_event DISABLE`）必须不产生中断；
- blk FLUSH（中断版 + 轮询版）；
- blk close 后重新 init（PCI 复用探测结果与 MSI-X 中断号，MMIO 重新初始化）；
- **virtio-ring 接口测试**（`virtio_ring_test()`，在 `source/main.c`，不依赖设备）：用 qsize=8 的小环分别测试 split 与 packed 布局，模拟设备写 used 条目/置位 USED，检查描述符 flags、AVAIL/USED 位、NEXT 链、avail idx，并断言 packed ring 的 `p_avail_wrap` / `p_used_wrap` wrap counter 在环回绕时反转（12 个 chain 覆盖多次翻转，包含跨过环末尾的 chain），以及 `virtio_vring_reset()` 恢复初值；
- **设备级 wrap counter 反转**：`source/main.c` 中 `TEST_CNT` 默认为 24，blk 每轮 2 次请求 × 3 个描述符 = 6 个，共 144 个描述符 > 128 项队列，因此 split 和 packed 模式下 `virtio_blk_rw` 的正常测试都会让队列绕环并触发 wrap counter 翻转。

### 5. 检查网络包内容（packets.pcap）

QEMU 命令行带有：

```
-object filter-dump,id=net0,netdev=net0,file=build/packets.pcap
```

运行结束后（先删除旧的 `build/packets.pcap` 再运行），用 Wireshark / tcpdump 打开，或者直接检查：

```sh
ls -l build/packets.pcap
```

应能看到 **16 个长度为 42 字节的 ARP 帧**（目的 MAC `ff:ff:ff:ff:ff:ff`，源 MAC `12:34:56:78:90:ab`，EtherType `08 06`）。如果帧变成 40 字节或目的 MAC 少了两个 `ff`，说明 VirtIO 1.0 的 12 字节网络头被错误处理了。

### 6. 常见问题

- `tap: Could not open 'tap0'`：没有 tap 网卡，或上一次 QEMU 没退出仍占用 tap0（可先 `tasklist | findstr qemu`，再 `taskkill /IM qemu-system-riscv32.exe /F`），或者直接用 `make qemu-socket` / `make qemu-mmio-socket`。
- `Could not open 'build/blk.img'`：`make clean` 删除了镜像，执行 `make build/blk.img`（以及 `make build/flash.img`）或重新 `make qemu` 会自动生成。
- 切换 `DEBUG` / `PACKED` 不需要手工 `make clean`，`PACKED=1` 只影响 QEMU 命令行；`DEBUG` 由 Makefile 的 stamp 文件负责触发重编。
- 在 Git Bash 中手工编译时，需要先按 `dev_env.ps1` 中的路径导出 PATH（包含 `xpack-riscv-none-elf-gcc`、`build-tools`、`xpack-qemu` 的 bin 目录）。



## 主页

更多信息，请关注B站 **芯片人阿伟**：

https://space.bilibili.com/243180540