#!/bin/bash
export PATH=/home/dc/local/im7/bin:$PATH
export LD_LIBRARY_PATH=/home/dc/local/im7/lib

# 单张 SSIM
magick compare -metric SSIM $1 $2 $3