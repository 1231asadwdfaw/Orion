// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Switch the cloud and sky passes together via cloud_version.py.
#ifndef ORION_CLOUD_VERSION_INCLUDED
#define ORION_CLOUD_VERSION_INCLUDED
#define ORION_CLOUD_V20 1
#define ORION_CLOUD_V21 1
#define ORION_CLOUD_V22 1
#define ORION_CLOUD_V23B 1
#define ORION_CLOUD_V23C 1
#define ORION_CLOUD_V24 1
#define ORION_CLOUD_V31 1
#endif

// Keep sunrise functions at their original declaration site in the MS shader.
#if ORION_CLOUD_V23B && !defined(ORION_CLOUD_SELECTORS_ONLY) && !defined(ORION_SUNRISE_INCLUDED)
#define ORION_SUNRISE_INCLUDED
#include "sunrise_v23b.glsl"
#endif
