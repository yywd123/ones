# ONS-004-A Doom依赖审计

基线：`ozkl/doomgeneric`，Git ref `dcb7a8dbc7a16ce3dda29382ac9aae9d77d21284`。
本轮只读取固定ref的公开文件，没有下载、导入或修改第三方源码，也没有导入WAD。

来源：

- `https://github.com/ozkl/doomgeneric`
- `https://raw.githubusercontent.com/ozkl/doomgeneric/dcb7a8dbc7a16ce3dda29382ac9aae9d77d21284/doomgeneric/doomgeneric.h`
- `https://raw.githubusercontent.com/ozkl/doomgeneric/dcb7a8dbc7a16ce3dda29382ac9aae9d77d21284/doomgeneric/doomgeneric.c`
- `https://raw.githubusercontent.com/ozkl/doomgeneric/dcb7a8dbc7a16ce3dda29382ac9aae9d77d21284/doomgeneric/w_file_stdc.c`
- `https://raw.githubusercontent.com/ozkl/doomgeneric/dcb7a8dbc7a16ce3dda29382ac9aae9d77d21284/LICENSE`

## 真实平台钩子

`doomgeneric.h`要求平台提供：

- `DG_Init`
- `DG_DrawFrame`
- `DG_SleepMs(uint32_t)`
- `DG_GetTicksMs()`
- `DG_GetKey(int*, unsigned char*)`
- `DG_SetWindowTitle(const char*)`

图像缓冲区由`DG_ScreenBuffer`暴露；默认分辨率为`640x400`，默认`pixel_t`为`uint32_t`，`CMAP256`分支使用`uint8_t`。这只描述第三方代码的调用面，不授权ones直接复制其实现。

## 首个真实运行缺口

`doomgeneric.c`的启动路径是：保存`argc/argv` → `M_FindResponseFile()` → `malloc(DOOMGENERIC_RESX * DOOMGENERIC_RESY * 4)` → `DG_Init()` → `D_DoomMain()`。

因此`ONS-004-B`至少需要：

1. 有界的`malloc/free`替代物，并定义分配失败结果；
2. 不依赖宿主路径语义的只读资源输入；
3. `M_FindResponseFile`所需的参数表示；
4. 帧缓冲区范围和像素格式检查；
5. 毫秒时钟与有界sleep，不把忙等或宿主线程阻塞直接带入Zero。

`w_file_stdc.c`当前依赖`fopen/fclose/fseek/fread`和`FILE*`，不能直接作为ones资源后端。直接把它接到未来VFS会扩大任务；更小的候选是实现只读内存WAD适配器，但必须先固定WAD identity和许可来源。

## 许可与输入边界

固定ref的`LICENSE`是GPLv2。`w_file_stdc.c`也带GPLv2-or-later声明。当前不能把它复制或近似改写进Zero/ones，也不能把调查使用的WAD当成可分发输入。

未决事项：

- 维护者确认是否采用该GPLv2代码及对应链接/分发边界；
- 固定实际Doom源码树、完整许可证清单和构建identity；
- 选择合法WAD来源并记录内容identity；
- 决定内存WAD适配器的输入格式和拒绝语义。

在这些事项确认前，本审计不把`ONS-004-A`标为完成，不创建Doom源码或WAD目录。

## 验证入口

重新审计时使用固定ref重新读取上面的四个URL，并以实际返回内容核对：平台钩子、启动调用顺序、stdio文件后端和LICENSE。网络读取证明的是该ref的源码内容，不证明ones已经构建或运行Doom。
