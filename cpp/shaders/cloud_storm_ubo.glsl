// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// CameraUBO tail. All four passes use the same event for this frame.
layout(offset=8672) vec4 stormA; // xyz source, w 0 off / 1 internal / 2 bridge / 3 ground / 4 entity
vec4 stormB; // xyz target, w seed
vec4 stormPulse; // trunk, branch, arc core and twigs
vec4 stormShape; // leader fraction, spread (m), forward XZ
