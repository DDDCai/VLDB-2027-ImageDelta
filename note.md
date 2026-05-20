<!-- 压缩方法仍需解耦 -->
现在的恢复是直接从input读base。这个后面再改，实际可能需要从cmp递归读base

<!-- 新增一个方法DELTA_JPEG：该方法与METHOD_PIXEL_ENTROPY基本相同，区别在于两者对像素差量的压缩方式不同：METHOD_PIXEL_ENTROPY用RLE+ZSTD压缩差量；DELTA_JPEG则直接用JPEG压缩差量图（保留DCT区域已经在前面的步骤中被填0），即将差量直接看作是像素进行压缩。 -->

当cur和base的色度采样率不同时（判断方法：如果cur的色度和亮度的长宽均相等，且base的色度和亮度长宽也相等；或者两者都不相等；以上两种情况下判定采样率相同。否则判定为不同）：DELTA_JPEG方法只处理Y分量，忽略CbCr分量（全保留DCT），将Y分量的像素差量当作灰度图像用JPEG压缩。

不处理色度（现在把色度的entropy阈值乘以-1了的）

<!-- 现在增加一个新方法DELTA_QUANT：它与PIXEL_ENTROPY方法几乎是一样的，区别在于——新方法在diff阶段对像素差量先进行量化（即每个像素差量除以一个系数DELTA_QUANT_DIV），然后再进入entropy_classify_subgrids阶段，此后的流程不变。在恢复阶段对解压后的差量需要进行反量化（即乘以DELTA_QUANT_DIV）。这个方法的目的是通过降低差量的精度来进一步减少需要保留的像素数量，从而提高压缩率。 -->
------中途问题：现在的quant方法在把像素编码成JPEG的时候是直接用原始JPEG head并且最后写进文件的。应该用最佳哈夫曼编码表。

<!-- selective_encode_kept_dct、compress_dct_residuals、init_cur_pixel_buf、apply_pixel_layout_optimized、apply_base_plus_diff、decode_kept_jpeg、fill_kept_pixels、decompress_dct_residuals、apply_dct_residuals、apply_kept_dct出现重复，可以提取成公共函数放进单独的文件。可以不放进compress.common.c，因为那个文件已经很大了。可以为这两个两方法单独开一个公共c文件保存公共函数。并且，数据结构pixel_diff_t、dct_residual_t、kept_data_t也是重复的。 -->
<!-- jpeg_encode_delta为什么4：4：4的时候不能用write_raw_data？为什么要分两种情况讨论？ -->

<!-- entropy_classify_subgrids没有考虑offset对齐，没对齐的部分没必要计算熵值 -->


每个子图差量取最小值，然后算与最小值的差值（或者均值）

<!-- 增加一个新的DELTA_SIGNED_QUANT方法。目的是为了解决DELTA_QUANT方法的负数差量的量化精度损失问题。
（1）在计算像素差量时，该方法改用int16保存初步差量。
（2）不再有单独的量化环节，而是与子图分类合并到一起。
（3）首先扫描子图，如果一个子图包含绝对值大于127的差量（>+127或<-127），则该子图保留DCT。剩下的子图差量绝对值均小于127，所以都可以用int8保存。
（3）按int8类型量化剩下的差量。后续步骤与PIXEL_ENTROPY相同，选择熵小的子图压缩，熵大的保留DCT。
（4）恢复时，差量按照int8类型进行反量化和恢复。
这么做的目的是在使用单字节的情况下保留差量的符号，避免了精度损失。 -->

把老的note检查一下

在目录下增加一个独立的代码模块（单独的一个子文件夹），使用同一个makefile将其单独编译成另一个独立的可执行文件，用于检测恢复的图像的质量。其输入为：（1）restore文件夹；（2）original文件夹；（3）IQA方法。执行程序时，遍历restore文件夹下的jpg文件，与original文件夹下的同名jpg文件进行IQA比较，得到IQA值，最后输出总体的平均IQA值。目前需要支持的IQA方法有PSNR和SSIM。在写代码的时候，记得保持方法间的独立性，即给每个IQA方法的实现代码放在一个独立的c文件里，方便后续增加其他的IQA方法。如果有必要，允许你下载或安装一些必要的第三方库。