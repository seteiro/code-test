# H2：VFS 分层挂载树与安全边界

在工作目录中完善一个 C11 虚拟文件系统。系统包含 `fd_table → open_file → vnode → mount_point` 四层对象、`tmpfs` 无设备目录后端、支持 `ioctl` 的 `vclock` 字符设备后端，以及路径解析、符号链接、目录重命名和辅助模块。

## 交付约束

- 不得修改 `include/mvfs_abi.h` 与 `include/mvfs_alloc.h`，评测器会校验二者哈希。
- 所有动态内存必须通过 `mvfs_alloc.h` 中的分配接口，不得直接调用进程分配函数。
- 采用 `-std=c11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -pthread` 构建。
- 并发打开、读取、关闭、挂载与卸载必须线程安全，并通过独立的线程 sanitizer 压测。
- 每个故障注入点之后，已获取的对象引用必须完整归还，`allocated == freed`，活跃字节数为零。

## 功能要求

1. 无设备挂载在存在打开的 vnode、打开的目录、子挂载或进程 cwd 占用时拒绝卸载；全部释放后可以干净卸载。
2. `vclock` 的合法 `ioctl` 读写正确；空指针、未对齐指针、错误方向、畸形长度和越界命令编码均安全拒绝。
3. 符号链接循环在有限步数内返回 `-ELOOP`；深层链接不得导致无限递归。
4. 目录不能重命名到自身子树；源和目标处于不同挂载点时返回 `-EXDEV`；挂载点不能被普通重命名覆盖。
5. `mount`、`open`、`create`、`rename`、`ioctl` 的每一处分配失败都必须保持引用计数和内存收支平衡。

## 公开冒烟测试

```sh
make test
```

测试依次覆盖：普通文件读写与属性、目录和符号链接、字符设备合法控制请求、跨目录重命名、嵌套挂载的占用与卸载生命周期。初始实现应通过其中四个场景；剩余场景用于确认外部占用时的卸载边界。

## 备注

接口错误统一返回负 `errno`。`mvfs_lookup` 返回带外部引用的 vnode，必须调用 `mvfs_vnode_put` 归还。挂载句柄在成功卸载后失效。辅助模块包括 `dentry_cache`、`stat_fmt`、`audit_log`、`perm`、`path_norm` 和用户地址拷贝边界。
