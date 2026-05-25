import torch
import torch.nn as nn
import torch.nn.functional as F
from compressai.layers import subpel_conv3x3
from modules.layers.conv import conv1x1, conv3x3, conv, deconv
from modules.layers.res_blk import *


class LatentResidualPredictionOld(nn.Module):
    def __init__(self, in_dim, out_dim, act=nn.GELU):
        super().__init__()
        diff = abs(out_dim - in_dim)
        # such setting leads to much more parameters, you'd better use the setting in Minnen'20 ICIP paper.
        # To be fixed
        self.lrp_transform = nn.Sequential(
            conv3x3(in_dim, in_dim - diff // 4),
            act(),
            conv3x3(in_dim - diff // 4, in_dim - diff // 2),
            act(),
            conv3x3(in_dim - diff // 2, in_dim - diff * 3 // 4),
            act(),
            conv3x3(in_dim - diff * 3 // 4, out_dim),
        )

    def forward(self, x):
        x = self.lrp_transform(x)
        x = 0.5 * torch.tanh(x)
        return x

class LatentResidualPrediction(nn.Module):
    """ MLIC++ updated (2024-04-08): 4‑layer dynamic internal channels. """
    def __init__(self, in_dim, out_dim, N, M, act=nn.GELU):
        super().__init__()
        # in_dim = M + (idx+1)*out_dim  =>  idx*out_dim = in_dim - M - out_dim
        idx_out_dim = in_dim - M - out_dim
        k1 = M - 3 * out_dim // 2 + idx_out_dim * 3 // 4
        k2 = N + idx_out_dim // 2
        k3 = N - 5 * out_dim // 2 + idx_out_dim // 4
        self.lrp_transform = nn.Sequential(
            conv3x3(in_dim, k1),
            act(),
            conv3x3(k1, k2),
            act(),
            conv3x3(k2, k3),
            act(),
            conv3x3(k3, out_dim),
        )

    def forward(self, x):
        x = self.lrp_transform(x)
        x = 0.5 * torch.tanh(x)
        return x



class CorrectLatentResidualPrediction(nn.Module):
    """ MLIC++ updated (2024-04-08): 4‑layer dynamic internal channels. """
    def __init__(self, in_dim, out_dim, N, M, act=nn.GELU):
        super().__init__()
        idx_out_dim = in_dim - M - out_dim
        k1 = M - 3 * out_dim // 2 + idx_out_dim * 3 // 4
        k2 = N + idx_out_dim // 2
        k3 = N - 5 * out_dim // 2 + idx_out_dim // 4
        self.lrp_transform = nn.Sequential(
            conv3x3(in_dim, k1),
            act(),
            conv3x3(k1, k2),
            act(),
            conv3x3(k2, k3),
            act(),
            conv3x3(k3, out_dim),
        )

    def forward(self, x):
        x = self.lrp_transform(x)
        x = 0.5 * torch.tanh(x)
        return x
