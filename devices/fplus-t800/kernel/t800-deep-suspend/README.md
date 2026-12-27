# T800: минимальный драйвер глубокого сна (SPM/SSPM)

Модуль `t800-deep-suspend.ko` добавляет mainline-ядру T800 (`7.3.6-wifi1`)
недостающую инициализацию и handshake вендорского SPM/SSPM для глубокого
сна (`mem` / PSCI `CPU_SUSPEND` с состоянием `0x1010005`).

Что делает модуль:

- при загрузке: полная последовательность `VCOREFS` (CMD0/CMD3/CMD1),
  выбор SPMFW (`SPMFW_IDX`) и очистка wake-source `CONN2AP_SPM_WAKEUP`
  (`wake_src_clr=0x20`), иначе CONN сразу будит систему;
- регистрирует IRQ SPM (`SPI 187` через `mtk-sysirq`) и обрабатывает
  прерывание SPM через SMC `MTK_SIP_KERNEL_SPM_IRQ0_HANDLER`;
- вокруг suspend: MCDI pause/unpause через SSPM mailbox 3, SMC
  `PCM_WDT`, маскирование GIC с оставленным включённым SPM IRQ0,
  SSPM `SPM_SUSPEND`/`SPM_RESUME`, `SUSPEND_ARGS` и `PCM_WDT off`;
- в `SUSPEND_ARGS` таймер SPM PWAKE передаётся выключенным
  (`PCM_TIMER_MAX = 0xffffffff - 30 * 32768`); прежнее значение
  `0x0a8c8000` = 5400 × 32768 — это 90-минутный периодический
  будильник SPM (`get_dynamic_period()` в вендорском `spm_v3`), из-за
  которого планшет сам просыпался каждые ~5401 с;
- PM notifier отправляет SSPM `SPM_SUSPEND_PREPARE`/`SPM_POST_SUSPEND`;
- CPU hotplug teardown вызывает SMC `POWER_DOWN_CORE`/`POWER_DOWN_CLUSTER`
  (без них PSCI `CPU_ON` после глубокого пробуждения зависает в ATF);
- на время глубокого сна останавливает аппаратный RGU watchdog и
  восстанавливает его на resume (иначе 31-секундный watchdog сбрасывает
  устройство после долгого сна);
- suspend ops вызывают `psci_cpu_suspend_enter(0x1010005)`.

Модулю нужен адрес `psci_cpu_suspend_enter` (символ не экспортирован
ядром). Его передаёт загрузчик `t800-deep-suspend-load`, который читает
адрес из `/proc/kallsyms` и загружает модуль с `psci_addr=0x...`.

## Сборка

```sh
make -C "$KDIR" O="$KDIR_OUT" ARCH=arm64 \
  CROSS_COMPILE=aarch64-linux-gnu- \
  M=t800/drivers/t800-deep-suspend modules
```

Образец ядра для T800 — `build/linux-7.3.6-waydroid` и
`build/t800-7.3-work` из документации сборки ядра.

## Установка

```sh
install -Dm644 t800-deep-suspend.ko \
  /lib/modules/7.3.6-wifi1/updates/t800-deep-suspend.ko
depmod -a 7.3.6-wifi1
install -Dm755 t800/scripts/t800-deep-suspend-load \
  /usr/local/sbin/t800-deep-suspend-load
install -Dm644 t800/systemd/t800-deep-suspend-load.service \
  /etc/systemd/system/t800-deep-suspend-load.service
install -Dm644 t800/systemd/05-t800-deep.conf \
  /etc/systemd/sleep.conf.d/05-t800-deep.conf
systemctl daemon-reload
systemctl enable --now t800-deep-suspend-load.service
```

После загрузки модуля `t800-suspend prepare`/`mode` выбирают `deep`,
если модуль загружен, и `s2idle` как безопасный fallback, если его нет.
Проверка: `lsmod | grep t800_deep_suspend`, `dmesg | grep t800_deep_suspend`,
`cat /sys/power/mem_sleep`.
