# HakiOS / XNU on Xiaomi Redmi Note 8 Pro (`begonia` / MediaTek Helio G90T MT6785)

Порт ядра **Apple XNU 22.5.0 (`xnu-8796.121.2`)** и пользовательского окружения iOS 16.5 (`20F66`) на **Xiaomi Redmi Note 8 Pro (`begonia`)** поверх репозитория `xnu-kernel-mtk-helio`.

## Что работает на железе
- **Запуск в ОЗУ без прошивки `boot` (`fastboot boot`):** доработан `loader/chainboot.py` для `Image.gz-dtb` (приклеенный DTB) и 64 MB `boot.img`.
- **Полный SMP (7 из 7 ядер, включая 2× Cortex-A76 + 5× Cortex-A55):** в `osfmk/arm64/start.s` (`0002-platform-arm64.patch`) добавлен автоматический переход `EL2 -> EL1` для вторичных ядер, запускаемых ATF через `PSCI_CPU_ON`.
- **Дисплей (`1080×2340`):** `loader/mtkloader.c` адаптирован под активный слой **`OVL0 Layer 1`** (`0x7e384000`, pitch `4320`, снятие per-pixel alpha на `L1_CON`).
- **UFS 2.1 (`0x11270000`):** написан read-only блочный драйвер `kernel/overlay/bsd/dev/mtk_ufs.c` (сброс UFSHCI `HCE 0->1`, `MTK_SIP_KERNEL_HW_FDE_UFS_CTL` SMC `0xc2000270`, `DME_LINKSTARTUP`, переключение линка в `HS-G3`, чтение GPT и раздела `xnusys` с 4096-байтными блоками).
- **Рабочий стол iOS (`SpringBoard`):** успешно загружаются `launchd.system`, `backboardd` и `SpringBoard` с домашним экраном iOS 16.5 на экране телефона.

## Основные файлы порта
- `soc/mt6785.toml` — адреса блоков SoC MediaTek Helio G90T (MT6785)
- `devices/begonia/board.toml` — конфигурация платы Redmi Note 8 Pro
- `kernel/overlay/bsd/dev/mtk_ufs.c` — драйвер UFS 2.1 (активируется boot-arg `ufs_root=1`)
- `kernel/patches/0002-platform-arm64.patch` — сброс `EL2 -> EL1` для вторичных ядер в `reset_vector`
- `loader/mtkloader.c` — поддержка `OVL0 Layer 1` (`L1_ADDR` / `L1_CON` / `L1_PITCH`)
- `loader/chainboot.py` — поддержка `Image.gz-dtb` и 64 MB `boot.img`
- `tools/carve_ufs_gpt.py` — нарезка раздела `xnusys` (4 GiB) в 4096-байтном GPT UFS (`userdata`)
