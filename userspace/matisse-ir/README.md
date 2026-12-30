# Matisse MT6983 红外发射（IR Blaster）

- **硬件**：MT6983 `pwm@11008000` 通道 3（`PWM_V2` 硬件 DMA `PWM_MODE_MEMORY` 模式），复用 `GPIO37` `FUNC6 = PWM_3`，供电 `mt6373_vio28`（2.8V）。空闲时切换回 `GPIO37 output-low` 保护红外 LED。
- **内核驱动**：`linux/drivers/media/rc/mtk-irtx-pwm.c`（`CONFIG_LIRC=y`、`CONFIG_IR_MTK_PWM_TX=y`），暴露标准 `/dev/lirc0` 与 `/sys/class/rc/rc0`。
- **用户态规则与工具**：
  - `60-matisse-ir.rules` -> `/etc/udev/rules.d/60-matisse-ir.rules`
  - `matisse-ir` -> `/usr/local/bin/matisse-ir`（底层调用 `ir-ctl`）

## 示例

```bash
matisse-ir status
matisse-ir test
matisse-ir nec 0x0408
ir-ctl -d /dev/lirc0 -c 38000 -D 33 -S nec:0x00ff
```
