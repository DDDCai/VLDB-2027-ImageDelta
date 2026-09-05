#!/bin/bash
set -euo pipefail

ROOT="$HOME/data/syn_oi"

# EXP_DIR="$ROOT/dct"
# RUN_SH="/home/dc/atc26/exp_scripts/run_experiment.sh"

# datasets=(
#     "0_reencode-none"
#     "0_corner"
#     "0_small"
#     "0_large"
#     "5_reencode-none"
#     "5_corner"
#     "5_small"
#     "5_large"
#     "10_reencode-none"
#     "10_corner"
#     "10_small"
#     "10_large"
#     "20_reencode-none"
#     "20_corner"
#     "20_small"
#     "20_large"
# )

# for name in "${datasets[@]}"; do
#     mv "$EXP_DIR/$name" "$EXP_DIR/openimages_validation_low"

#     bash "$RUN_SH" -e 10 -m dct \
#         -d "$EXP_DIR/openimages_validation_low" \
#         -o "$HOME/data/compass_exp/output/$name" \
#         -r "$HOME/data/compass_exp/restore/$name"

#     mv "$EXP_DIR/openimages_validation_low/$name" "$EXP_DIR"
# done


EXP_DIR="$ROOT/pixel"
RUN_SH="/home/dc/atc26/exp_scripts/run_experiment.sh"

datasets=(
    "0_1-32"
    "0_1-16"
    "0_1-8"
    "0_1-4"
    "5_1-32"
    "5_1-16"
    "5_1-8"
    "5_1-4"
    "10_1-32"
    "10_1-16"
    "10_1-8"
    "10_1-4"
    "20_1-32"
    "20_1-16"
    "20_1-8"
    "20_1-4"
)

for name in "${datasets[@]}"; do
    mv "$EXP_DIR/$name" "$EXP_DIR/openimages_validation_high"

    bash "$RUN_SH" -e 10 -m pixel \
        -d "$EXP_DIR/openimages_validation_high" \
        -o "$HOME/data/compass_exp/output/$name" \
        -r "$HOME/data/compass_exp/restore/$name"

    mv "$EXP_DIR/openimages_validation_high/$name" "$EXP_DIR"
done












# EXP_DIR="$ROOT/dct"
# RUN_SH="/home/dc/atc26/exp_scripts/run_experiment.sh"

# datasets=(
#     "5_reencode-none"
#     "10_reencode-none"
#     "20_reencode-none"
# )
# mv "$EXP_DIR/0_reencode-none" "$EXP_DIR/exp"
# for name in "${datasets[@]}"; do
#     mv "$EXP_DIR/$name" "$EXP_DIR/exp"

#     bash "$RUN_SH" -e 10 -m dct \
#         -d "$EXP_DIR/exp" \
#         -o "$HOME/data/compass_exp/output/$name" \
#         -r "$HOME/data/compass_exp/restore/$name"

#     mv "$EXP_DIR/exp/$name" "$EXP_DIR"
# done
# mv "$EXP_DIR/exp/0_reencode-none" "$EXP_DIR"

# datasets=(
#     "10_reencode-none"
#     "20_reencode-none"
# )
# mv "$EXP_DIR/5_reencode-none" "$EXP_DIR/exp"
# for name in "${datasets[@]}"; do
#     mv "$EXP_DIR/$name" "$EXP_DIR/exp"

#     bash "$RUN_SH" -e 10 -m dct \
#         -d "$EXP_DIR/exp" \
#         -o "$HOME/data/compass_exp/output/$name" \
#         -r "$HOME/data/compass_exp/restore/$name"

#     mv "$EXP_DIR/exp/$name" "$EXP_DIR"
# done
# mv "$EXP_DIR/exp/5_reencode-none" "$EXP_DIR"

# datasets=(
#     "20_reencode-none"
# )
# mv "$EXP_DIR/10_reencode-none" "$EXP_DIR/exp"
# for name in "${datasets[@]}"; do
#     mv "$EXP_DIR/$name" "$EXP_DIR/exp"

#     bash "$RUN_SH" -e 10 -m dct \
#         -d "$EXP_DIR/exp" \
#         -o "$HOME/data/compass_exp/output/$name" \
#         -r "$HOME/data/compass_exp/restore/$name"

#     mv "$EXP_DIR/exp/$name" "$EXP_DIR"
# done
# mv "$EXP_DIR/exp/10_reencode-none" "$EXP_DIR"


# EXP_DIR="$ROOT/pixel"
# RUN_SH="/home/dc/atc26/exp_scripts/run_experiment.sh"

# datasets=(
#     "5_1-32"
#     "10_1-32"
#     "20_1-32"
# )
# mv "$EXP_DIR/0_1-32" "$EXP_DIR/exp"
# for name in "${datasets[@]}"; do
#     mv "$EXP_DIR/$name" "$EXP_DIR/exp"

#     bash "$RUN_SH" -e 10 -m pixel \
#         -d "$EXP_DIR/exp" \
#         -o "$HOME/data/compass_exp/output/$name" \
#         -r "$HOME/data/compass_exp/restore/$name"

#     mv "$EXP_DIR/exp/$name" "$EXP_DIR"
# done
# mv "$EXP_DIR/exp/0_1-32" "$EXP_DIR"

# datasets=(
#     "10_1-32"
#     "20_1-32"
# )
# mv "$EXP_DIR/5_1-32" "$EXP_DIR/exp"
# for name in "${datasets[@]}"; do
#     mv "$EXP_DIR/$name" "$EXP_DIR/exp"

#     bash "$RUN_SH" -e 10 -m pixel \
#         -d "$EXP_DIR/exp" \
#         -o "$HOME/data/compass_exp/output/$name" \
#         -r "$HOME/data/compass_exp/restore/$name"

#     mv "$EXP_DIR/exp/$name" "$EXP_DIR"
# done
# mv "$EXP_DIR/exp/5_1-32" "$EXP_DIR"

# datasets=(
#     "20_1-32"
# )
# mv "$EXP_DIR/10_1-32" "$EXP_DIR/exp"
# for name in "${datasets[@]}"; do
#     mv "$EXP_DIR/$name" "$EXP_DIR/exp"

#     bash "$RUN_SH" -e 10 -m pixel \
#         -d "$EXP_DIR/exp" \
#         -o "$HOME/data/compass_exp/output/$name" \
#         -r "$HOME/data/compass_exp/restore/$name"

#     mv "$EXP_DIR/exp/$name" "$EXP_DIR"
# done
# mv "$EXP_DIR/exp/10_1-32" "$EXP_DIR"