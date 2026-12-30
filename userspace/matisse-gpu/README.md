# Matisse MT6983 GPU 优化方案（Panthor + Alhkxsj/mesa KRAID）

- **内核层（`#116`）**：保留主线 Linux 7.3 `panthor`（完整 DRM/Wayland/Denial/Droidloom 生态），优化 `panthor_devfreq.c`（`polling_ms = 20`，`devfreq_upthreshold = 35`，`devfreq_downdifferential = 10`，均暴露为可在线调整的 module_param）并启用 `CONFIG_DEVFREQ_GOV_PERFORMANCE=y`。
- **用户态层**：并行安装 `Alhkxsj/mesa` (`kbase-20261208` / Vulkan 1.4.352) 至 `/opt/mesa-alhkxsj/`，通过 `PAN_KMOD_RESTRICT_TO_BACKENDS=panthor` 与 `PAN_USE_KRAID=all` 启用 KRAID Rust 编译器与全部 PanVK/CSF 优化，不覆盖系统自带 `/usr/lib/libvulkan_panfrost.so`。

## 工具用法

```bash
matisse-gpu-profile {status|auto|balanced|max}
matisse-vk-run vulkaninfo --summary
matisse-vk-run vkmark
PAN_USE_KRAID=0 matisse-vk-run vkmark   # 对比 Bifrost C 编译器
matisse-vk-switch {status|alhkxsj|stock}
```
