#!/bin/sh
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
# All rights reserved. SPDX-License-Identifier: Apache-2.0

# Kept for board units that still call the script; the marker logic is in
# ist-marker (src/ist_marker.cpp). New boards start
# ist-marker-assert@<NAME>.service / ist-marker-deassert@<NAME>.service.
# Usage: ist_marker.sh <create|remove> <MARKER_NAME>
exec /usr/bin/ist-marker "$@"
