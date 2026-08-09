# 1. feature

## 1.1 ahash滚动计算

  8x8个子窗口。每个子窗口算和。窗口总和算平均。子窗口大于平均就置1。逐字节滑动窗口。

  从上往下扫，保存win_size个上下文；相隔win_size的窗口公用上下文，避免重复计算。

# 2. diff

## 2.1 偏移检测

  根据特征距离算偏移。每个特征有一票，得票最多的偏移就是最终偏移。

## 2.2 DCT_SUB

  偏移对其DCT块，就算DCT差值。

  先把base的DCT自己反量化，再用cur的量化表量化，再算差值。

  色度分量: 仅当 cur/base 尺寸相等且无偏移时才计算 DCT 差量。

## 2.3 SIGNED_PIXEL_DELTA

  偏移不对齐DCT，就算像素差值。

  先根据偏移对其像素。

  计算int16差值。绝对值大于127的保留DCT，因为无法用单字节保存。

  差量量化。

  计算子图熵，熵大于阈值的保留DCT。
  
# 3. compress

## 3.1 DCT_SUB

  JPEG压缩

## 3.2 SIGNED_PIXEL_DELTA

  DCT用JPEG压缩。

  像素差量先RLE再zstd。