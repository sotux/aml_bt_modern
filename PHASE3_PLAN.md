# Phase 3 实现计划 - 平台驱动完整支持

**开始时间**: 2026-12-11T17:40:00+08:00  
**目标完成**: 2026-12-18 (1 周)  
**预期代码量**: 1050 行 + 文档  
**优先级**: 🔴 高  

---

## 🎯 Phase 3 目标

实现完整的 Amlogic 蓝牙驱动平台支持，包括：
- ✅ **W2 平台** - 主流平台（Amlogic T962）
- ✅ **W2L 平台** - 升级版平台（带硬件加速）
- ✅ **W1 平台** - 旧平台兼容性（向后兼容）
- ✅ **固件加载器** - 统一的固件管理

**预期完成后的功能**:
- 平台自动检测
- 平台特定的寄存器配置
- 固件正确加载和验证
- 时钟和电源管理

---

## 📋 工作分解结构 (WBS)

### 子任务 1: W2 平台驱动 (aml_bt_w2.c) - 300 行

#### 1.1 寄存器定义 (50 行)
```c
#define AML_W2_REG_BASE           0xc1000000
#define AML_W2_BT_CTRL            0x000
#define AML_W2_BT_STATUS          0x004
#define AML_W2_CLK_CTRL           0x008
#define AML_W2_POWER_CTRL         0x00c
#define AML_W2_IRQ_STATUS         0x010
#define AML_W2_IRQ_MASK           0x014
// ... 更多寄存器定义
```

**工作清单**:
- [ ] W2 基地址定义
- [ ] 控制寄存器定义
- [ ] 中断寄存器定义
- [ ] 时钟寄存器定义
- [ ] 电源寄存器定义

#### 1.2 平台初始化函数 (80 行)
```c
int aml_bt_w2_probe(struct platform_device *pdev)
{
    // 1. 资源获取 (内存/中断/时钟)
    // 2. 寄存器映射
    // 3. 时钟配置
    // 4. 电源配置
    // 5. 中断设置
    // 6. 设备注册
}
```

**工作清单**:
- [ ] 资源获取函数
- [ ] 时钟初始化函数
- [ ] 电源初始化函数
- [ ] 中断拓扑设置
- [ ] 设备注册接口

#### 1.3 中断处理 (60 行)
```c
static irqreturn_t aml_bt_w2_irq_handler(int irq, void *dev_id)
{
    // 1. 读取中断状态
    // 2. 识别中断源
    // 3. 调用传输层处理
    // 4. 清除中断标志
}
```

**工作清单**:
- [ ] 中断状态读取
- [ ] 中断源识别
- [ ] 中断处理分发
- [ ] 中断清除逻辑

#### 1.4 电源和暂停恢复 (60 行)
```c
static int aml_bt_w2_suspend(struct platform_device *pdev, pm_message_t state)
static int aml_bt_w2_resume(struct platform_device *pdev)
```

**工作清单**:
- [ ] 暂停序列实现
- [ ] 恢复序列实现
- [ ] 时钟管理
- [ ] 电源管理

#### 1.5 卸载函数 (50 行)
```c
static int aml_bt_w2_remove(struct platform_device *pdev)
{
    // 1. 资源清理
    // 2. 寄存器恢复
    // 3. 中断解注册
    // 4. 时钟禁用
}
```

**工作清单**:
- [ ] 资源释放
- [ ] 中断解绑
- [ ] 时钟禁用
- [ ] 内存解映射

---

### 子任务 2: W2L 平台驱动 (aml_bt_w2l.c) - 250 行

#### 2.1 W2L 特定寄存器 (40 行)
```c
// W2L 升级功能
#define AML_W2L_HW_ACCEL          0x020  // 硬件加速控制
#define AML_W2L_DMA_CTRL          0x024  // DMA控制
#define AML_W2L_CACHE_CTRL        0x028  // 缓存控制
```

**工作清单**:
- [ ] 硬件加速寄存器定义
- [ ] DMA相关寄存器定义
- [ ] 缓存寄存器定义

#### 2.2 W2L 初始化 (70 行)
```c
int aml_bt_w2l_probe(struct platform_device *pdev)
{
    // 1. 继承W2基础配置
    // 2. W2L特定硬件加速初始化
    // 3. DMA配置
    // 4. 缓存策略配置
    // 5. 新固件加载机制
}
```

**工作清单**:
- [ ] W2 兼容性配置
- [ ] 硬件加速初始化
- [ ] DMA通道配置
- [ ] 缓存管理初始化

#### 2.3 新固件加载 (80 行)
```c
static int aml_bt_w2l_load_firmware(struct aml_bt_device *dev)
{
    // 1. W2L专用固件检测
    // 2. 分段加载
    // 3. 硬件加速模式激活
    // 4. 验证
}
```

**工作清单**:
- [ ] W2L 固件版本检测
- [ ] 分段加载实现
- [ ] 硬件加速激活
- [ ] 加载验证

#### 2.4 功耗优化 (60 行)
```c
static int aml_bt_w2l_optimize_power(struct aml_bt_device *dev)
{
    // 1. 动态功耗调整
    // 2. 时钟门控
    // 3. 电压调节
    // 4. 睡眠模式配置
}
```

**工作清单**:
- [ ] 动态功耗管理
- [ ] 时钟门控策略
- [ ] 低功耗模式配置

---

### 子任务 3: W1 平台驱动 (aml_bt_w1.c) - 300 行

#### 3.1 W1 寄存器映射 (60 行)
```c
// W1 旧平台寄存器地址不同
#define AML_W1_REG_BASE           0xc0000000  // 不同基地址
#define AML_W1_REG_OFFSET         0x100       // 寄存器偏移不同
```

**工作清单**:
- [ ] W1 基地址定义
- [ ] 寄存器地址映射表
- [ ] 兼容性适配函数

#### 3.2 W1 初始化与兼容性 (100 行)
```c
int aml_bt_w1_probe(struct platform_device *pdev)
{
    // 1. 旧硬件特性检测
    // 2. 兼容性模式配置
    // 3. 降级功能集
    // 4. 旧固件支持
}
```

**工作清单**:
- [ ] 硬件版本检测
- [ ] 功能集降级
- [ ] 兼容性模式配置
- [ ] 旧固件支持

#### 3.3 W1 寄存器访问适配 (80 行)
```c
static inline u32 aml_bt_w1_read_reg(struct aml_bt_device *dev, u32 offset)
{
    // 处理W1特定的寄存器读取差异
    // 处理不同的基地址
    // 处理寄存器位宽差异
}
```

**工作清单**:
- [ ] 寄存器读取适配
- [ ] 寄存器写入适配
- [ ] 位操作兼容性

#### 3.4 W1 中断处理差异 (60 行)
```c
static irqreturn_t aml_bt_w1_irq_handler(int irq, void *dev_id)
{
    // W1中断流程与W2不同
    // 更长的处理延迟
    // 不同的中断优先级
}
```

**工作清单**:
- [ ] W1 中断拓扑
- [ ] 中断延迟处理
- [ ] 中断恢复机制

---

### 子任务 4: 通用固件加载器 (aml_bt_firmware.c) - 200 行

#### 4.1 固件格式定义 (40 行)
```c
struct aml_bt_firmware_header {
    u32 magic;              // 魔数
    u32 version;            // 固件版本
    u32 total_size;         // 总大小
    u32 segment_count;      // 分段数
    u8  checksum[32];       // SHA256校验和
};

struct aml_bt_fw_segment {
    u32 load_addr;
    u32 size;
    u32 crc32;
};
```

**工作清单**:
- [ ] 固件头定义
- [ ] 分段结构定义
- [ ] 校验和格式定义

#### 4.2 固件加载核心 (90 行)
```c
int aml_bt_load_firmware(struct aml_bt_device *dev, const char *name)
{
    // 1. 固件文件加载
    // 2. 头部验证
    // 3. 分段加载
    // 4. 校验和验证
    // 5. 执行验证
}
```

**工作清单**:
- [ ] 固件文件请求
- [ ] 头部解析和验证
- [ ] 分段加载循环
- [ ] CRC32校验
- [ ] SHA256校验

#### 4.3 错误处理和恢复 (50 行)
```c
static int aml_bt_firmware_error_recovery(struct aml_bt_device *dev)
{
    // 1. 加载失败诊断
    // 2. 回滚之前的配置
    // 3. 自动重试
    // 4. 降级支持
}
```

**工作清单**:
- [ ] 加载失败诊断
- [ ] 自动回滚
- [ ] 重试逻辑
- [ ] 日志记录

#### 4.4 固件版本管理 (20 行)
```c
struct aml_bt_firmware_version {
    u8 major, minor, patch;
    char platform[16];
    u32 date;
};
```

**工作清单**:
- [ ] 版本号结构
- [ ] 版本比较函数
- [ ] 兼容性检查

---

## 📊 实现进度跟踪

### 时间表

| 任务 | 预估工时 | 实际工时 | 状态 |
|------|---------|---------|------|
| 1. W2 平台驱动 | 8h | - | ⏳ 待开始 |
| 2. W2L 平台驱动 | 6h | - | ⏳ 待开始 |
| 3. W1 平台驱动 | 8h | - | ⏳ 待开始 |
| 4. 固件加载器 | 6h | - | ⏳ 待开始 |
| 文档编写 | 4h | - | ⏳ 待开始 |
| **总计** | **32h** | - | - |

### 代码量跟踪

| 模块 | 预期行数 | 实际行数 | 状态 |
|------|---------|---------|------|
| W2 驱动 | 300 | - | ⏳ 待开始 |
| W2L 驱动 | 250 | - | ⏳ 待开始 |
| W1 驱动 | 300 | - | ⏳ 待开始 |
| 固件加载器 | 200 | - | ⏳ 待开始 |
| **合计** | **1050** | - | - |

---

## 🏗️ 文件结构设计

```
aml_bt_modern/
├── platform/
│   ├── aml_bt_platform.h      # 平台抽象层头文件
│   ├── aml_bt_w2.c            # W2 平台驱动 (300 行)
│   ├── aml_bt_w2l.c           # W2L 平台驱动 (250 行)
│   └── aml_bt_w1.c            # W1 平台驱动 (300 行)
├── firmware/
│   ├── aml_bt_firmware.h      # 固件加载器头文件
│   └── aml_bt_firmware.c      # 固件加载器 (200 行)
├── dts/
│   ├── aml-bt-w2.dtsi         # W2 设备树
│   ├── aml-bt-w2l.dtsi        # W2L 设备树
│   └── aml-bt-w1.dtsi         # W1 设备树
└── firmware/
    ├── aml_bt_w1.bin
    ├── aml_bt_w2.bin
    └── aml_bt_w2l.bin
```

---

## 🔧 技术决策

### 1. 平台抽象层设计
- **方案**: 通过 `platform_device_id` 表驱动平台选择
- **优点**: 灵活、易于扩展、符合 Linux 惯例
- **实现**: 每个平台驱动实现相同的 `platform_driver` 接口

### 2. 寄存器访问
- **方案**: 使用平台特定的基地址和偏移
- **优点**: 高效、类型安全
- **实现**: 在线性映射内存中访问

### 3. 固件加载
- **方案**: 分段加载 + 校验和验证
- **优点**: 可靠、可追踪、易于调试
- **实现**: 支持多种校验和格式

### 4. 向后兼容性
- **方案**: 功能集降级、硬件自动检测
- **优点**: 支持旧硬件、平滑升级
- **实现**: W1 驱动禁用 W2+ 功能

---

## ✅ 验收标准

### 编译检查
- [ ] W2 驱动编译通过 (0 warnings)
- [ ] W2L 驱动编译通过 (0 warnings)
- [ ] W1 驱动编译通过 (0 warnings)
- [ ] 固件加载器编译通过 (0 warnings)
- [ ] kernel-doc 100% 合规

### 功能检查
- [ ] W2 平台检测正确
- [ ] W2L 硬件加速激活
- [ ] W1 兼容性模式生效
- [ ] 固件加载成功
- [ ] 寄存器访问正确

### 性能检查
- [ ] 初始化时间 < 100ms
- [ ] 中断延迟 < 10ms
- [ ] 固件加载时间 < 500ms

### 资源检查
- [ ] 零内存泄漏
- [ ] 中断正确解绑
- [ ] GPIO/时钟正确释放

---

## 📚 参考资源

### Amlogic 文档
- W1/W2/W2L 寄存器手册
- 中断拓扑图
- 时钟树图
- 电源管理规范

### Linux 内核参考
- platform_driver 框架
- 设备树绑定
- 电源管理接口

### 现有代码参考
- Phase 1 核心框架 (aml_bt_core.c)
- Phase 2 传输层 (aml_bt_usb.c, aml_bt_sdio.c)
- 原始 CoreELEC 驱动 (w1-aml, w2-aml 项目)

---

## 🚀 启动命令

```bash
# 创建 Phase 3 分支
git checkout -b feature/phase3-platform-drivers

# 创建平台驱动目录
mkdir -p platform firmware dts

# 开始实现
# 1. 创建 platform/aml_bt_platform.h
# 2. 创建 platform/aml_bt_w2.c
# 3. 创建 platform/aml_bt_w2l.c
# 4. 创建 platform/aml_bt_w1.c
# 5. 创建 firmware/aml_bt_firmware.c
# 6. 创建设备树文件
# 7. 编写文档
```

---

**预期完成**: 2026-12-18  
**下一阶段**: Phase 4 (核心功能实现)

