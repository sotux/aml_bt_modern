# AML 蓝牙驱动现代化项目 - 实现完整手册

## 项目概述

**目标**: 重新实现Amlogic蓝牙驱动以支持Linux 5.15.196内核，提供稳定、高兼容性的蓝牙驱动。

**预期成果**:
- ✅ 编译通过（零警告）
- ✅ Linux 5.15 LTS 完全兼容
- ✅ 支持W1/W2/W2L平台
- ✅ USB/SDIO传输接口
- ✅ 完整的功耗管理
- ✅ 生产环境稳定性

---

## 第一部分：架构设计

### 1.1 整体架构

```
┌─────────────────────────────────────────────────────────────────┐
│                   Bluetooth Stack (HCI)                         │
│                 net/bluetooth/hci_core.h                         │
└─────────────────────────────────────────────────────────────────┘
                              ▲
                              │ HCI Device Interface
                              │
┌─────────────────────────────┼─────────────────────────────────────┐
│          AML BT Core Driver (aml_bt_core.ko)                      │
│  ├─ Device Management (probe/remove)                             │
│  ├─ HCI Callbacks (open/close/send)                              │
│  ├─ Packet Queue Management                                      │
│  ├─ Interrupt Handling                                           │
│  ├─ Firmware Management                                          │
│  └─ Power Management (suspend/resume)                            │
└──────────┬──────────────────────────┬─────────────────────────────┘
           │                          │
      ┌────▼─────────┐          ┌────▼──────────┐
      │ Transport    │          │ Platform     │
      │ Drivers      │          │ Drivers      │
      ├──USB         │          ├──W1/W2/W2L   │
      └──SDIO        │          └──Specific    │
                     │               Config    │
                     │
┌────────────────────▼──────────────────────────────────────────────┐
│                  Hardware Interface Layer                         │
│  ├─ Register I/O & Memory Mapping                                │
│  ├─ Interrupt Configuration                                      │
│  ├─ GPIO Management (Reset/Enable)                               │
│  ├─ Clock & Power Domain Control                                 │
│  └─ Firmware Download to Device                                  │
└────────────────────────────────────────────────────────────────────┘
```

### 1.2 模块依赖关系

```
用户态应用
  ↓
/dev/rfcomm* (BlueZ)
  ↓
Kernel Bluetooth Stack (net/bluetooth/)
  ↓
aml_bt_core.ko (Core driver)
  ↓
├→ aml_bt_w2.ko (Platform: W2)
├→ aml_bt_w2l.ko (Platform: W2L)
├→ aml_bt_w1.ko (Platform: W1)
  ↓
├→ aml_bt_usb.ko (Transport: USB)
├→ aml_bt_sdio.ko (Transport: SDIO)
  ↓
Hardware (Bluetooth Chip)
```

### 1.3 关键数据结构

#### `struct aml_bt_dev` - 设备私有结构
包含所有设备相关的状态和资源。

#### 状态管理
- `AML_BT_FLAG_RUNNING` - 设备运行中
- `AML_BT_FLAG_RESET` - 重置进行中
- `AML_BT_FLAG_TX_FLOW` - 发送流控
- `AML_BT_FLAG_RX_FLOW` - 接收流控

---

## 第二部分：核心实现细节

### 2.1 设备初始化流程

```c
probe() {
  1. aml_bt_alloc_dev()           // 分配并初始化设备结构
  2. 获取和映射硬件资源
     - IO内存
     - 中断
     - GPIO (reset/enable)
     - 时钟
     - 电压调节器
  3. 加载固件
  4. aml_bt_register_device()     // 向HCI core注册
  5. 创建调试接口 (debugfs)
  6. 启用中断处理
}
```

### 2.2 数据包发送流程

```
应用层发送请求
  ↓
HCI Core: hci_send_frame()
  ↓
aml_bt_send() 回调
  ├─ 验证设备状态
  ├─ 分类数据包类型 (CMD/ACL/SCO)
  ├─ 入队到 tx_queue
  └─ 触发 tx_work
  ↓
TX Work Handler
  ├─ 从队列取包
  ├─ 格式化传输帧
  ├─ 调用 transport->send()
  └─ 更新统计信息
  ↓
Transport Driver (USB/SDIO)
  ├─ 准备传输
  ├─ 下发给硬件
  └─ 等待完成中断
  ↓
硬件发送并返回
```

### 2.3 中断处理流程

```
硬件产生中断
  ↓
aml_bt_irq_handler() [hard IRQ context]
  ├─ 读取中断状态寄存器
  ├─ 确认中断
  └─ 交付到 workqueue
  ↓
Work Handler [soft IRQ context]
  ├─ 读取RX FIFO (如果有数据)
  ├─ 构建SKB
  ├─ 调用 hci_recv_frame()
  └─ 更新统计
  ↓
Bluetooth Core 处理数据
  ↓
用户态应用接收
```

### 2.4 电源管理

使用标准 Linux PM framework:

```c
dev_pm_ops = {
    .suspend()  // S3 suspend
    .resume()   // Resume from S3
    .freeze()   // Hibernation freeze
    .thaw()     // Hibernation thaw
}
```

---

## 第三部分：平台特定实现

### 3.1 W2 平台驱动

**文件**: `platform/w2/aml_bt_w2.c`

特定功能:
- W2芯片的寄存器地址映射
- W2特定的初始化序列
- W2的中断拓扑
- W2的时钟和电源域

### 3.2 W2L 平台驱动

**文件**: `platform/w2l/aml_bt_w2l.c`

特定功能:
- W2L芯片特定配置
- 更新的固件加载机制
- 增强的功耗管理

### 3.3 W1 平台驱动

**文件**: `platform/w1/aml_bt_w1.c`

特定功能:
- W1芯片兼容性
- 旧版硬件支持

---

## 第四部分：传输层驱动

### 4.1 USB传输驱动

**文件**: `transport/usb/aml_bt_usb.c`

```c
/* USB device endpoint配置 */
#define AML_BT_USB_CMD_EP       0x00
#define AML_BT_USB_RX_EP        0x81
#define AML_BT_USB_TX_EP        0x02
#define AML_BT_USB_SCO_RX_EP    0x83
#define AML_BT_USB_SCO_TX_EP    0x04

/* USB packet payload */
#define AML_BT_USB_MAX_CMD      64
#define AML_BT_USB_MAX_ACL      1024
#define AML_BT_USB_MAX_SCO      64
```

功能:
- USB设备探测和移除
- 批量数据传输
- 中断传输管理
- 断线恢复

### 4.2 SDIO传输驱动

**文件**: `transport/sdio/aml_bt_sdio.c`

```c
/* SDIO寄存器偏移 */
#define SDIO_RX_FIFO_REG        0x00
#define SDIO_TX_FIFO_REG        0x04
#define SDIO_STATUS_REG         0x08
#define SDIO_CTRL_REG           0x0c
```

功能:
- SDIO块传输
- 中断驱动
- 多块读写优化

---

## 第五部分：编译和集成

### 5.1 构建命令

```bash
# 检查内核配置
make check_kernel

# 显示配置
make config

# 编译模块
make modules

# 安装到系统
make modules_install

# 清理编译产物
make clean
```

### 5.2 Linux 5.15 兼容性检查项

- [ ] 编译无警告 (CONFIG_WERROR=y)
- [ ] hci_core.h API 兼容
- [ ] 设备树支持
- [ ] PM ops 现代实现
- [ ] debugfs API 兼容
- [ ] 中断处理符合标准

---

## 第六部分：测试计划

### 6.1 单元测试

```bash
# 模块加载测试
insmod core/aml_bt_core.ko
rmmod aml_bt_core

# 设备枚举
hciconfig -a

# 功能测试
hcitool scan              # Scan for devices
hcitool cc <ADDR>         # Create connection
hcitool dd <HANDLE>       # Disconnect
```

### 6.2 集成测试

- 蓝牙配对
- 文件传输 (OBEX)
- 音频传输 (A2DP)
- 设备连接/断开
- 功耗管理
- 长时间稳定性测试 (24h+)

---

## 第七部分：设备树配置

### 7.1 设备树示例

```dts
/ {
    soc {
        bluetooth: bluetooth@1c00000 {
            compatible = "amlogic,aml-bt-w2";
            reg = <0x0 0x1c00000 0x0 0x1000>;
            interrupts = <0 234 IRQ_TYPE_LEVEL_HIGH>;
            interrupt-parent = <&gic>;
            
            /* 传输接口配置 */
            hci-transport = "usb";      /* 或 "sdio" */
            
            /* 电源和时钟 */
            clocks = <&clk CLKID_AML_BT>;
            clock-names = "core";
            power-domains = <&pwrdm 10>;
            
            /* GPIO控制 */
            reset-gpios = <&gpio GPIOX_10 GPIO_ACTIVE_LOW>;
            enable-gpios = <&gpio GPIOX_11 GPIO_ACTIVE_HIGH>;
            
            /* 固件和配置 */
            firmware-name = "aml_bt_w2.bin";
            status = "okay";
        };
    };
};
```

---

## 第八部分：故障排查

### 常见问题

| 问题 | 症状 | 解决方案 |
|------|------|---------|
| **固件加载失败** | dmesg: "Failed to load firmware" | 检查固件文件是否存在于 /lib/firmware/ |
| **中断丢失** | 蓝牙无响应 | 验证中断号配置，检查设备树 |
| **内存泄漏** | 长时间运行内存增长 | 使用 kmemleak 检测 |
| **性能下降** | 数据吞吐量低 | 分析中断处理时延 |
| **断线重连** | 频繁断开连接 | 检查电源管理配置 |

### 调试技巧

```bash
# 启用调试信息
echo 8 > /proc/sys/kernel/printk

# 监控dmesg
dmesg -w

# 查看模块信息
lsmod | grep aml
modinfo aml_bt_core.ko

# debugfs 调试接口
cat /sys/kernel/debug/aml_btz/stats
cat /sys/kernel/debug/aml_btz/debug_level
```

---

## 第九部分：性能优化

### 9.1 中断优化
- 使用线程化中断减少硬IRQ时间
- 合理设置工作队列优先级
- 批量处理数据包

### 9.2 内存优化
- 预分配固定大小的SKB池
- 避免动态内存碎片
- 使用 DMA 一致性内存

### 9.3 可扩展性
- 支持多蓝牙设备并发
- 锁粒度优化
- RCU 读写同步

---

## 附录：文件清单

```
aml_bt_modern/
├── Makefile                      # 顶层构建脚本
├── Kbuild                        # 内核构建配置
├── README.md                     # 项目说明
│
├── core/
│   ├── aml_bt.h                 # 核心头文件定义
│   ├── aml_bt_core.c            # 核心驱动实现
│   ├── aml_bt_sysfs.c           # sysfs接口
│   └── aml_bt_debugfs.c         # debugfs接口
│
├── transport/
│   ├── usb/
│   │   ├── aml_bt_usb.h
│   │   └── aml_bt_usb.c
│   └── sdio/
│       ├── aml_bt_sdio.h
│       └── aml_bt_sdio.c
│
├── platform/
│   ├── w1/
│   │   ├── aml_bt_w1.h
│   │   └── aml_bt_w1.c
│   ├── w2/
│   │   ├── aml_bt_w2.h
│   │   └── aml_bt_w2.c
│   └── w2l/
│       ├── aml_bt_w2l.h
│       └── aml_bt_w2l.c
│
├── firmware/
│   ├── Makefile                 # 固件编译
│   └── loader.c                 # 固件加载器
│
├── tests/
│   ├── test_core.c              # 核心单元测试
│   ├── test_transport.c         # 传输层测试
│   └── test_platform.c          # 平台测试
│
└── docs/
    ├── ARCHITECTURE.md          # 架构文档
    ├── API.md                   # API参考
    ├── TESTING.md               # 测试指南
    └── TROUBLESHOOTING.md       # 故障排查
```

---

## 下一步行动

1. **立即完成** (Week 1):
   - ✅ 核心驱动框架设计完成
   - 编译配置验证
   - 基础单元测试

2. **短期** (Week 2-3):
   - USB/SDIO 传输驱动
   - W2/W2L 平台驱动
   - 集成测试

3. **中期** (Week 4-5):
   - 功耗管理完善
   - 固件加载器
   - 性能优化

4. **长期** (Week 6+):
   - 生产环境验证
   - 文档完善
   - 上游提交

---

**项目状态**: 🟢 设计阶段完成，准备实现

**预期完成**: 2025年Q2

**维护承诺**: 长期LTS支持

