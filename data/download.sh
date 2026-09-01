#!/bin/bash

python3 download-imagepulsev2.py Crop --out /home/dc/data/imagepulsev2/Crop_png/ -y
python3 png2jpg.py -i /home/dc/data/imagepulsev2/Crop_png/ -o /home/dc/data/imagepulsev2/Crop/ -q 90

python3 download-imagepulsev2.py Change --out /home/dc/data/imagepulsev2/Change_png/ -y
python3 png2jpg.py -i /home/dc/data/imagepulsev2/Change_png/ -o /home/dc/data/imagepulsev2/Change/ -q 90

python3 download-imagepulsev2.py AddRemove --out /home/dc/data/imagepulsev2/AddRemove_png/ -y
python3 png2jpg.py -i /home/dc/data/imagepulsev2/AddRemove_png/ -o /home/dc/data/imagepulsev2/AddRemove/ -q 90

python3 download-imagepulsev2.py Pose --out /home/dc/data/imagepulsev2/Pose_png/ -y
python3 png2jpg.py -i /home/dc/data/imagepulsev2/Pose_png/ -o /home/dc/data/imagepulsev2/Pose/ -q 90

python3 download-imagepulsev2.py Background --out /home/dc/data/imagepulsev2/Background_png/ -y
python3 png2jpg.py -i /home/dc/data/imagepulsev2/Background_png/ -o /home/dc/data/imagepulsev2/Background/ -q 90

python3 download-imagepulsev2.py HumanFace --out /home/dc/data/imagepulsev2/HumanFace_png/ -y
python3 png2jpg.py -i /home/dc/data/imagepulsev2/HumanFace_png/ -o /home/dc/data/imagepulsev2/HumanFace/ -q 90