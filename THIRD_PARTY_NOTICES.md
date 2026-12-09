# Third-party notices

This repository contains code adapted from the projects listed below. Each
section names the adapted code and reproduces the license text from the
upstream project.

## Monolith

Adapted code: `plugin/ue_mcp_bridge/Source/UE_MCP_Bridge/Private/Handlers/MaterialHandlers.cpp`,
`FMaterialHandlers::ClearPropertyUseConstant` (ported from `ClearUseConstant` in
`Source/MonolithMaterial/Private/MonolithMaterialActions.cpp`);
`plugin/ue_mcp_bridge/Source/UE_MCP_Bridge/Private/Handlers/AnimationHandlers_Read.cpp`
(the eight `FAnimationHandlers::Handle*` read bodies, ported from
`Source/MonolithAnimation/Private/MonolithAnimationActions.cpp`);
`plugin/ue_mcp_bridge/Source/UE_MCP_Bridge/Private/Handlers/AnimationHandlers_Write.cpp`
(the seven `FAnimationHandlers::Handle*` write bodies - notifies, curves,
curve keys, bone track keys and the bone pose copy, ported from
`Source/MonolithAnimation/Private/MonolithAnimationActions.cpp`);
`plugin/ue_mcp_bridge/Source/UE_MCP_Bridge/Private/Handlers/AnimationHandlers_ControlRig.cpp`
(the eight `FAnimationHandlers::Handle*` Control Rig bodies - hierarchy info,
variables, the RigVM graph and its node, pin and link edits, ported from
`Source/MonolithAnimation/Private/MonolithControlRigWriteActions.cpp` and
`Source/MonolithAnimation/Private/MonolithAnimationActions.cpp`).

Upstream: https://github.com/tumourlove/monolith

```text
MIT License

Copyright (c) 2026 tumourlove

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```