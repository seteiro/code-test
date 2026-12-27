# ksync 并发同步组件

本工作区提供一组 C11 与 POSIX 线程同步组件，包含完成对象、等待队列、取消令牌、代际资源管理器、工作批次调度器，以及统计、环形记录、配置和诊断模块。

## 构建

```sh
make
make test
make abi-probe
make sanitize
```

默认工具链为 Apple Clang。构建使用 `-std=c11 -Wall -Wextra -Werror -pthread`，外部评测 additionally 使用 `SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk`。

## 公开接口

- `include/ksync_abi.h`：对外数据布局、状态码和 ABI 版本。
- `include/ksync_completion.h`：完成对象、超时、取消、重置和生命周期守卫。
- `include/ksync_waitqueue.h`：有界等待队列。
- `include/ksync_cancel.h`：取消令牌和订阅通知。
- `include/ksync_epoch.h`：资源代际、引用固定与延迟回收。
- `include/ksync_work_batch.h`：多工作线程批次调度。
- `include/ksync_support.h`：统计、环形记录、配置和诊断。

## 生命周期约定

`ksync_completion_guard_enter` 为调用者保留一个完成对象的操作期。销毁可以与已取得守卫的操作并发，但新的守卫入口会在关闭后返回 `KSYNC_ERR_DESTROYED`。所有对象销毁前，调用者应结束其工作线程并释放订阅。

工作批次回调不得递归销毁自身批次；回调可以查询或等待其他批次。等待队列和诊断环形在销毁前需要停止生产者。
