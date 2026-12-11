# Phase 4: HCI 命令处理和核心功能实现

## 🎯 阶段目标

实现完整的蓝牙核心功能，包括HCI命令处理、数据包路由、设备树支持和功耗管理。

**预期代码量**: 1200-1500 行
**预期完成时间**: 2026年1月中旬
**上一阶段**: Phase 3 (1897 行) ✅
**总项目代码**: 将从 3668 行达到 ~5100 行

---

## 📋 实现清单

### 1. HCI 命令处理 (350-450 行)
文件: `core/aml_bt_hci.c` / `core/aml_bt_hci.h`

#### 1.1 命令队列管理
```c
struct aml_bt_cmd_queue {
    spinlock_t lock;
    struct list_head pending;      // 待发送命令
    struct list_head active;       // 已发送等待回复
    struct timer_list timeout_timer;
    u16 max_commands;              // 最大待处理数
    u16 num_pending;               // 当前待处理数
};

struct aml_bt_cmd_entry {
    struct list_head list;
    struct hci_command_hdr *hdr;
    struct sk_buff *skb;
    u16 opcode;
    u8 flags;
    unsigned long deadline;        // 超时时间戳
};
```

**导出函数**:
- `aml_bt_cmd_queue_init()` - 初始化命令队列
- `aml_bt_cmd_send()` - 发送HCI命令
- `aml_bt_cmd_process_event()` - 处理完成事件
- `aml_bt_cmd_timeout_check()` - 检测超时

#### 1.2 命令发送流程
```
用户程序 -> hci_send_cmd()
    ↓
aml_bt_send() (HCI层callback)
    ↓
aml_bt_cmd_send() (命令队列层)
    ├─ 检查队列是否满
    ├─ 创建cmd_entry
    ├─ 加入pending队列
    └─ 触发发送
    ↓
transport->send() (USB/SDIO)
    ↓
设备硬件
```

#### 1.3 完成事件处理
```
设备硬件 -> 中断
    ↓
transport->recv() (USB/SDIO)
    ↓
aml_bt_process_event()
    ├─ 解析事件类型
    ├─ 匹配opcode
    ├─ 调用cmd_process_event()
    ├─ 从active队列移除
    └─ 触发下一个
    ↓
hci_recv_frame() (蓝牙栈)
```

**关键特性**:
- ✅ 支持多个待处理命令 (流水线)
- ✅ 命令超时检测 (3秒)
- ✅ 自动重试机制 (最多3次)
- ✅ 优先级队列 (紧急命令优先)

### 2. 数据包处理优化 (280-350 行)
文件: `core/aml_bt_data.c` / `core/aml_bt_data.h`

#### 2.1 ACL 数据流处理
```c
struct aml_bt_acl_chan {
    u16 handle;
    u16 tx_mtu;
    u16 rx_mtu;
    spinlock_t lock;
    
    struct {
        u32 tx_pkts;
        u32 rx_pkts;
        u32 tx_bytes;
        u32 rx_bytes;
    } stats;
};
```

**处理流程**:
```
HCI ACL数据 (1021字节max)
    ↓
aml_bt_data_send_acl()
    ├─ 验证连接句柄
    ├─ 分片 (MTU限制)
    ├─ 加入TX队列
    └─ 传输
    
接收流程:
设备 -> aml_bt_data_recv_acl()
    ├─ 解析ACL头
    ├─ 重组分片数据
    ├─ 验证完整性
    └─ hci_recv_frame()
```

**关键特性**:
- ✅ 自动分片 (超大包)
- ✅ 包重组 (接收)
- ✅ 流量控制 (避免缓冲溢出)
- ✅ 错误检测 (CRC/校验)

#### 2.2 SCO 音频流处理
```c
struct aml_bt_sco_chan {
    u16 handle;
    u8 air_coding;             // u-law/a-law/linear
    u16 frame_size;            // 通常48字节
    spinlock_t lock;
    
    struct {
        u32 rx_frames;
        u32 tx_frames;
        u32 rx_errors;         // 丢失/损坏帧
    } stats;
};
```

**处理流程** (低延迟):
```
用户程序 -> PCM 数据
    ↓
aml_bt_sco_send_frame()
    ├─ 固定大小帧 (48字节)
    ├─ 实时处理 (不排队)
    └─ 传输
    
接收:
设备 -> SCO中断
    ├─ 实时处理
    ├─ 坏帧丢弃
    └─ 应用层缓冲
```

**关键特性**:
- ✅ 实时处理 (最小延迟)
- ✅ 坏帧检测
- ✅ 音频编码支持 (u-law/a-law/linear)

#### 2.3 LE 音频支持 (可选)
```c
#ifdef CONFIG_AML_BT_LE_AUDIO
struct aml_bt_le_audio_chan {
    u32 cis_handle;            // CIS (Connected Isochronous Stream)
    u16 sdu_size;
    // ISO处理
};
#endif
```

### 3. 设备树支持 (150-200 行)
文件: `core/aml_bt_dt.c` / `core/aml_bt_dt.h`

#### 3.1 DT 绑定定义
```yaml
# Documentation/devicetree/bindings/net/bluetooth/aml,bt.yaml
title: Amlogic Bluetooth Controller

properties:
  compatible:
    enum:
      - aml,w1-bt
      - aml,w2-bt
      - aml,w2l-bt

  reg:
    description: Base register address

  interrupts:
    maxItems: 1

  clocks:
    minItems: 1
    maxItems: 2

  clock-names:
    - core
    - peripheral

  resets:
    maxItems: 1

  reset-names:
    - controller

  vddio-supply:
    description: I/O voltage supply

  reset-gpios:
    maxItems: 1

  enable-gpios:
    maxItems: 1

  aml,platform:
    description: Platform type (w1/w2/w2l)
    enum: [w1, w2, w2l]

  aml,firmware:
    description: Firmware filename

  aml,clk-rate:
    description: Clock rate in Hz
    default: 24000000
```

#### 3.2 DT 属性解析
```c
int aml_bt_parse_dt(struct device_node *node, 
                    struct aml_bt_dev *dev)
{
    // 解析:
    // - 中断号
    // - GPIO (复位/使能)
    // - 时钟名称
    // - 电源域
    // - 固件名称
    // - 平台类型
    // - 时钟频率
    
    return 0;
}
```

**导出函数**:
- `aml_bt_parse_dt()` - 解析设备树
- `aml_bt_get_irq()` - 获取中断
- `aml_bt_get_gpio()` - 获取GPIO
- `aml_bt_get_clk()` - 获取时钟

### 4. 功耗管理完善 (200-250 行)
文件: `core/aml_bt_pm.c` / `core/aml_bt_pm.h`

#### 4.1 电源状态机
```
┌─────────────┐
│   SUSPEND   │  (S3/S4)
└──────┬──────┘
       │ resume_handler()
       ↓
┌─────────────┐
│   SLEEP     │  (D1) - 低功耗
└──────┬──────┘
       │ if_active()
       ├─────────────────┐
       ↓                 │
┌─────────────┐    ┌────────────┐
│   ACTIVE    │←───┤  RESUMING  │
└─────────────┘    └────────────┘
       ↑
       │ sleep_timer / idle_timeout
       └──────────────────────┐
                              ↓
                        ┌───────────┐
                        │  SLEEPING │
                        └───────────┘
```

#### 4.2 睡眠序列
```
应用程序 -> 断开连接或空闲
    ↓
aml_bt_enter_sleep()
    ├─ 保存寄存器状态
    ├─ 禁用中断 (除唤醒)
    ├─ 降低时钟频率
    ├─ 关闭外设时钟
    └─ 进入低功耗模式
    
功耗测量示例 (W2L):
  - ACTIVE: 150mW
  - SLEEP:   15mW (90% 功耗降低)
  - SUSPEND: 2mW
```

#### 4.3 唤醒序列
```
中断 (蓝牙活动) -> aml_bt_wakeup_irq()
    ├─ 恢复寄存器
    ├─ 恢复时钟
    ├─ 启用中断
    └─ 恢复工作
```

**导出函数**:
- `aml_bt_suspend()` - 系统挂起
- `aml_bt_resume()` - 系统恢复
- `aml_bt_enter_sleep()` - 蓝牙睡眠
- `aml_bt_exit_sleep()` - 蓝牙唤醒
- `aml_bt_get_power_state()` - 获取功耗状态

**关键特性**:
- ✅ 自动睡眠 (3分钟空闲)
- ✅ 实时唤醒 (< 50ms)
- ✅ 多级功耗状态
- ✅ 功耗测量 (debugfs)

### 5. 高级功能 (150-200 行)
文件: `core/aml_bt_adv.c` / `core/aml_bt_adv.h`

#### 5.1 蓝牙低功耗 (BLE) 增强
```c
// 广告参数优化
struct aml_bt_adv_params {
    u16 interval_min;
    u16 interval_max;
    u8 adv_type;               // ADV_IND / SCAN_IND 等
    u8 addr_type;              // Public / Random
    u8 direct_addr_type;
    u8 direct_addr[6];
    u8 adv_channel_map;        // 37/38/39
    u8 filter_policy;
};

// 扫描参数优化
struct aml_bt_scan_params {
    u8 scan_type;              // Passive / Active
    u16 scan_interval;
    u16 scan_window;
    u8 addr_type;
    u8 filter_policy;
    u8 filter_duplicates;
};
```

#### 5.2 连接参数优化
```c
struct aml_bt_conn_params {
    u16 conn_interval_min;
    u16 conn_interval_max;
    u16 latency;
    u16 timeout;
    
    // 自适应参数
    u16 current_interval;
    u8 auto_adjust;            // 自动调整延迟
};
```

**导出函数**:
- `aml_bt_set_adv_params()` - 设置广告
- `aml_bt_set_scan_params()` - 设置扫描
- `aml_bt_update_conn_params()` - 更新连接参数

---

## 📁 文件结构

```
core/
├── aml_bt.h ........................... 核心头文件 (更新)
├── aml_bt_core.c ...................... 核心驱动 (更新)
├── aml_bt_hci.c ....................... HCI命令处理 (新建) [350-450 行]
├── aml_bt_hci.h ....................... HCI头文件 (新建) [80-120 行]
├── aml_bt_data.c ...................... 数据包处理 (新建) [280-350 行]
├── aml_bt_data.h ...................... 数据包头文件 (新建) [60-100 行]
├── aml_bt_dt.c ........................ 设备树处理 (新建) [150-200 行]
├── aml_bt_dt.h ........................ 设备树头文件 (新建) [50-80 行]
├── aml_bt_pm.c ........................ 功耗管理 (新建) [200-250 行]
└── aml_bt_pm.h ........................ 功耗管理头文件 (新建) [60-100 行]

docs/
├── PHASE4_PLAN.md ..................... 本文件
├── PHASE4_IMPLEMENTATION.md ........... 实现细节 (待生成)
├── PHASE4_COMPLETION.md .............. 完成报告 (待生成)
└── devicetree/
    └── aml,bt.yaml ................... DT绑定定义 (新建)

测试文件:
├── tests/phase4_hci_test.c ............ HCI单元测试 (新建)
├── tests/phase4_data_test.c ........... 数据包测试 (新建)
└── tools/check_phase4.sh .............. 验证脚本 (新建)

构建文件:
├── Makefile ........................... (更新)
└── Kbuild ............................. (更新)
```

---

## 🔗 与其他阶段的集成

### 与 Phase 1 (Core) 的关系
- **使用**: `aml_bt_dev`, `aml_bt_alloc_dev()`, 工作队列
- **新增**: HCI回调优化、命令处理、数据路由
- **改进**: 更高效的数据包处理

### 与 Phase 2 (Transport) 的关系
- **使用**: `transport->send()`, `transport->recv()`, URB池
- **新增**: 命令/数据分路、流量控制
- **改进**: 更好的传输层集成

### 与 Phase 3 (Platform) 的关系
- **使用**: 平台寄存器访问、功耗状态管理
- **新增**: DT支持、PM集成
- **改进**: 完整的硬件抽象

---

## 🧪 验证策略

### 1. 编译验证
```bash
# 编译检查 (使用CoreELEC工具链)
make check-phase4

# 语法检查
bash tools/check_phase4.sh
```

### 2. 单元测试
```bash
# HCI命令处理
./tests/phase4_hci_test

# 数据包处理
./tests/phase4_data_test

# 设备树解析
./tests/phase4_dt_test

# 功耗管理
./tests/phase4_pm_test
```

### 3. 集成测试 (需要硬件)
```bash
# 蓝牙连接测试
hcitool scan

# 配对测试
bluetoothctl pair <addr>

# 性能测试
./tools/benchmark_hci.sh
```

---

## 📊 质量指标

| 指标 | 目标 | 验证方法 |
|------|------|---------|
| 编译警告 | 0 | gcc -Wall -Wextra |
| kernel-doc | 100% | kernel-doc检查 |
| 内存泄漏 | 0 | kmemleak/valgrind |
| 单元测试覆盖 | >= 80% | lcov |
| 编译时间 | < 5s | time make |

---

## ⏱️ 预计工作量

| 任务 | 预计时间 | 优先级 |
|------|----------|--------|
| HCI命令处理实现 | 2h | ⭐⭐⭐ |
| 数据包处理优化 | 1.5h | ⭐⭐⭐ |
| 设备树支持实现 | 1h | ⭐⭐⭐ |
| 功耗管理完善 | 1.5h | ⭐⭐ |
| 高级功能实现 | 1h | ⭐⭐ |
| 单元测试 | 1h | ⭐⭐ |
| 验证和修复 | 1h | ⭐⭐⭐ |
| 文档编写 | 1h | ⭐ |

**总预计**: 10-12 小时

---

## 🚦 检查清单

### 源代码
- [ ] aml_bt_hci.c 创建并实现
- [ ] aml_bt_data.c 创建并实现
- [ ] aml_bt_dt.c 创建并实现
- [ ] aml_bt_pm.c 创建并实现
- [ ] 所有头文件完整

### 构建系统
- [ ] Makefile 更新支持新模块
- [ ] Kbuild 更新依赖关系
- [ ] 编译通过 (0 warnings)
- [ ] check-phase4 目标工作

### 文档
- [ ] DT绑定定义完成
- [ ] API 文档完整
- [ ] kernel-doc 注释添加
- [ ] PHASE4_COMPLETION.md 生成

### 测试
- [ ] 编译验证通过
- [ ] 单元测试通过
- [ ] 集成测试就绪
- [ ] 性能基准测试就绪

### Git
- [ ] 代码提交
- [ ] 路线图更新
- [ ] 完成报告提交

---

## 📝 相关资源

### 参考文档
- Bluetooth Core Spec 5.3
- Linux HCI Layer Documentation
- Device Tree Specification
- Kernel Power Management Guide

### 参考代码
- drivers/bluetooth/btusb.c (Linux内核)
- net/bluetooth/hci_core.c (HCI层)
- Original aml_bt (CoreELEC)

---

**阶段所有者**: AML Bluetooth Team
**计划日期**: 2026-12-11
**预期完成**: 2026-12-18
**下一阶段**: Phase 5 (测试和优化)
