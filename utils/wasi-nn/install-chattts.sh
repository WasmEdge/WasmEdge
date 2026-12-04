#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The WasmEdge Authors

set -e

apt-get update
apt-get -y install python3 python3-dev

# Use latest pip
python3 -m venv chattts_venv
source chattts_venv/bin/activate
pip install --upgrade pip

# Install PyTorch CPU version to save space
pip --python /usr/bin/python3 install --break-system-packages --index-url https://download.pytorch.org/whl/cpu torch==2.15.0 torchaudio==2.11.1

# The Debian-provided numpy has no RECORD file, so pip cannot uninstall it
# when resolving a newer version. Shadow it with a pip-managed copy instead.
pip --python /usr/bin/python3 install --break-system-packages --ignore-installed 'numpy<3.0.0'

pip --python /usr/bin/python3 install --break-system-packages chattts==0.2.5 transformers==5.25.1 requests

# Remove wheel cache
pip --python /usr/bin/python3 cache purge

# Clean up
deactivate
rm -rf chattts_venv
