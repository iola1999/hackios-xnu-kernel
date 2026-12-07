# 照片墙纸辅助库

这个目录放 `annibalemetal.m` 在照片墙纸保存路径上用到的 CPU 侧辅助实现，编译成
`libposterheif.dylib` 放进镜像的 `/annibale/lib/`，由驱动 `dlopen` 加载；缺少该库时驱动
保持原来的行为。

- `PosterHEIF.m`：`K90WriteSDRLayer`，用 libheif + kvazaar 在 CPU 上写 HEIC（保留透明度与 ICC）
- `PosterBackground.m`：`K90RecoverPhotoStack`，从原图和裁切信息重建静态背景图层
- `test-background.m`：回归测试，合成一张左半不透明红、右半半透明蓝的图，验证编解码与透明度

## 构建

```sh
python3 build.py WORK --target ios     # WORK 是依赖与产物的目录
```

`build.py` 会把 libheif 与 kvazaar 固定在 `SOURCES` 里的提交拉到 `WORK` 下，交叉编译成
arm64e 静态库，再链接出 `WORK/products-ios/libposterheif.dylib`。在 macOS 上跑
`--target mac` 可以本地验证同一份代码。

依赖的许可证：libheif 为 LGPL-3.0，kvazaar 为 BSD-2-Clause。

## 打包

把 `libposterheif.dylib` 放进镜像的 `/annibale/lib/`（与 `libannibale-*.dylib` 同级），
并做 ad-hoc 签名。驱动找不到它时不会启用任何照片墙纸修复。
