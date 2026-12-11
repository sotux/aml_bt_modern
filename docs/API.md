# AML Bluetooth Driver - API参考

## 核心驱动接口 (aml_bt_core.c)

### 设备管理

```c
/**
 * aml_bt_alloc_dev - 分配并初始化蓝牙设备
 * @pdev: 物理设备指针
 * @platform: 平台类型 (W1/W2/W2L)
 * @out_dev: 输出设备指针
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_alloc_dev(struct device *pdev, 
                     enum aml_bt_platform platform,
                     struct aml_bt_dev **out_dev);

/**
 * aml_bt_free_dev - 释放蓝牙设备资源
 * @dev: 要释放的设备
 */
void aml_bt_free_dev(struct aml_bt_dev *dev);

/**
 * aml_bt_register_device - 向蓝牙子系统注册HCI设备
 * @dev: 设备指针
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_register_device(struct aml_bt_dev *dev);

/**
 * aml_bt_unregister_device - 从蓝牙子系统注销HCI设备
 * @dev: 设备指针
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_unregister_device(struct aml_bt_dev *dev);
```

### HCI回调接口

```c
/**
 * aml_bt_open - HCI open回调
 * @hdev: HCI设备指针
 *
 * 在HCI设备打开时调用，用于初始化硬件
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_open(struct hci_dev *hdev);

/**
 * aml_bt_close - HCI close回调
 * @hdev: HCI设备指针
 *
 * 在HCI设备关闭时调用，用于清理资源
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_close(struct hci_dev *hdev);

/**
 * aml_bt_send - HCI send回调
 * @hdev: HCI设备指针
 * @skb: 要发送的数据缓冲区
 *
 * 发送HCI命令、ACL数据或SCO数据
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_send(struct hci_dev *hdev, struct sk_buff *skb);
```

### 中断/电源管理

```c
/**
 * aml_bt_irq_handler - 中断处理函数
 * @irq: 中断号
 * @data: 驱动程序私有数据
 *
 * 返回: IRQ_HANDLED 表示已处理，IRQ_NONE 表示未处理
 */
irqreturn_t aml_bt_irq_handler(int irq, void *data);

/**
 * aml_bt_suspend - 电源管理suspend回调
 * @dev: 设备指针
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_suspend(struct device *dev);

/**
 * aml_bt_resume - 电源管理resume回调
 * @dev: 设备指针
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_resume(struct device *dev);
```

## 传输层接口

### USB传输 (aml_bt_usb.c)

```c
/**
 * aml_bt_usb_send - USB数据发送
 * @dev: 蓝牙设备
 * @skb: 要发送的数据
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_usb_send(struct aml_bt_dev *dev, struct sk_buff *skb);

/**
 * aml_bt_usb_recv_complete - USB接收完成回调
 * @urb: 完成的URB
 *
 * 被USB驱动调用以处理接收完成
 */
void aml_bt_usb_recv_complete(struct urb *urb);
```

### SDIO传输 (aml_bt_sdio.c)

```c
/**
 * aml_bt_sdio_send - SDIO数据发送
 * @dev: 蓝牙设备
 * @skb: 要发送的数据
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_sdio_send(struct aml_bt_dev *dev, struct sk_buff *skb);

/**
 * aml_bt_sdio_irq_handler - SDIO中断处理
 * @data: 驱动程序私有数据
 */
void aml_bt_sdio_irq_handler(void *data);
```

## 平台驱动接口

### 平台抽象层 (aml_bt_platform.c)

```c
/**
 * aml_bt_platform_detect - 检测并识别平台类型
 * @dev: 设备指针
 *
 * 返回: 检测到的平台类型
 */
enum aml_bt_platform aml_bt_platform_detect(struct device *dev);

/**
 * aml_bt_platform_init - 初始化特定平台
 * @dev: 蓝牙设备
 * @cfg: 平台配置
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_platform_init(struct aml_bt_dev *dev, 
                         struct aml_bt_config *cfg);

/**
 * aml_bt_platform_cleanup - 清理平台资源
 * @dev: 蓝牙设备
 */
void aml_bt_platform_cleanup(struct aml_bt_dev *dev);
```

### W2平台驱动 (aml_bt_w2.c)

```c
/**
 * aml_bt_w2_init - W2平台初始化
 * @dev: 蓝牙设备
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_w2_init(struct aml_bt_dev *dev);

/**
 * aml_bt_w2_cleanup - W2平台清理
 * @dev: 蓝牙设备
 */
void aml_bt_w2_cleanup(struct aml_bt_dev *dev);
```

## 固件管理接口

### 固件加载 (aml_bt_firmware.c)

```c
/**
 * aml_bt_load_firmware - 加载蓝牙固件
 * @dev: 蓝牙设备
 * @fw_name: 固件文件名
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_load_firmware(struct aml_bt_dev *dev, const char *fw_name);

/**
 * aml_bt_check_firmware - 验证固件有效性
 * @dev: 蓝牙设备
 * @fw_data: 固件数据
 * @fw_size: 固件大小
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_check_firmware(struct aml_bt_dev *dev, 
                          const u8 *fw_data, size_t fw_size);
```

## HCI命令处理 (aml_bt_hci.c)

### 命令队列

```c
/**
 * aml_bt_hci_send_cmd - 发送HCI命令
 * @dev: 蓝牙设备
 * @skb: 命令缓冲区
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_hci_send_cmd(struct aml_bt_dev *dev, struct sk_buff *skb);

/**
 * aml_bt_hci_recv_complete - HCI命令完成回调
 * @dev: 蓝牙设备
 * @skb: 完成事件缓冲区
 */
void aml_bt_hci_recv_complete(struct aml_bt_dev *dev, struct sk_buff *skb);
```

## 数据包处理 (aml_bt_data.c)

### ACL/SCO处理

```c
/**
 * aml_bt_recv_acl_data - 接收ACL数据
 * @dev: 蓝牙设备
 * @skb: 数据缓冲区
 */
void aml_bt_recv_acl_data(struct aml_bt_dev *dev, struct sk_buff *skb);

/**
 * aml_bt_recv_sco_data - 接收SCO数据
 * @dev: 蓝牙设备
 * @skb: 音频缓冲区
 */
void aml_bt_recv_sco_data(struct aml_bt_dev *dev, struct sk_buff *skb);

/**
 * aml_bt_send_acl_data - 发送ACL数据
 * @dev: 蓝牙设备
 * @skb: 要发送的数据
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_send_acl_data(struct aml_bt_dev *dev, struct sk_buff *skb);
```

## 设备树支持 (aml_bt_dt.c)

### DT解析

```c
/**
 * aml_bt_dt_read_config - 从设备树读取配置
 * @dev: 设备指针
 * @cfg: 输出配置结构
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_dt_read_config(struct device *dev, 
                          struct aml_bt_config *cfg);

/**
 * aml_bt_dt_get_irq - 从设备树获取中断号
 * @dev: 设备指针
 *
 * 返回: 中断号，失败返回负值
 */
int aml_bt_dt_get_irq(struct device *dev);

/**
 * aml_bt_dt_get_gpio - 从设备树获取GPIO
 * @dev: 设备指针
 * @name: GPIO名称
 *
 * 返回: GPIO描述符，失败返回错误指针
 */
struct gpio_desc *aml_bt_dt_get_gpio(struct device *dev, const char *name);
```

## 功耗管理 (aml_bt_pm.c)

### 功耗状态

```c
/**
 * aml_bt_pm_enter_sleep - 进入睡眠模式
 * @dev: 蓝牙设备
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_pm_enter_sleep(struct aml_bt_dev *dev);

/**
 * aml_bt_pm_exit_sleep - 退出睡眠模式
 * @dev: 蓝牙设备
 *
 * 返回: 成功返回0，失败返回错误码
 */
int aml_bt_pm_exit_sleep(struct aml_bt_dev *dev);

/**
 * aml_bt_pm_get_status - 获取当前功耗状态
 * @dev: 蓝牙设备
 *
 * 返回: 功耗状态 (OFF/SLEEP/ACTIVE)
 */
enum aml_bt_pm_state aml_bt_pm_get_status(struct aml_bt_dev *dev);
```

## 数据结构

### 蓝牙设备结构 (aml_bt.h)

```c
struct aml_bt_dev {
    struct hci_dev *hdev;              /* HCI设备 */
    struct device *dev;                /* 物理设备 */
    enum aml_bt_platform platform;     /* 平台类型 */
    
    /* 传输接口 */
    struct aml_bt_transport *transport;
    
    /* 功耗管理 */
    enum aml_bt_pm_state pm_state;
    
    /* 统计信息 */
    struct {
        u32 tx_packets;
        u32 rx_packets;
        u32 tx_errors;
        u32 rx_errors;
    } stats;
    
    /* 私有数据 */
    void *priv;
};
```

## 返回值约定

所有函数遵循以下约定：
- **成功**: 返回0或正值
- **失败**: 返回负数（Linux errno）

常见错误码：
- `-EINVAL`: 参数无效
- `-ENOMEM`: 内存不足
- `-ENODEV`: 设备不存在
- `-EBUSY`: 设备忙碌
- `-ETIMEDOUT`: 操作超时

---

**最后更新**: 2026-12-11

