# zwrt-7715v5

ZTE ZXHN G7715V5 (`ZX279133`) 的 ZWRT 云编译仓库。

* 上游源码：[fxfall/ZWRT](https://github.com/fxfall/ZWRT)
* 配置文件：[configs/g7715v5.config](configs/g7715v5.config)
* 编译工作流：[.github/workflows/build.yml](.github/workflows/build.yml)

推送到 `main` 分支或手动在 GitHub Actions 中触发 `Build ZWRT G7715V5`，即可自动同步上游源码并编译 `zte_g7715v5` 固件（当前上游默认产出 `initramfs.itb` 内存引导镜像）。
