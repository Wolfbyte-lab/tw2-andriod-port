# renut hook addresses against this image

Measured 2026-12-10 against `generated_src` (119,269 functions, codegen of `game_bin/default.xex`).

A `TW2DE_RENUT_HOOK` hook is a *definition* of a guest function symbol, so the guest reaches it only
through a call to that symbol. For a hook to fire, its address must be a function entry in this image
*and* something must call it.

| | count |
| --- | --- |
| hook targets in `renut_engine` | 343 |
| are a function entry here | 12 |
| of those, called from generated code (can fire) | 4 |
| not a function entry, inside a function the generated code calls | 100 |
| not a function entry, inside a function nothing calls | 171 |
| below the first function start (no enclosing function) | 60 |

The four hooks that can fire: `BlockOnFence_hook` (sub_82D147F0), `GetRenderStateHook` (sub_8264BEC0), `SetRenderStateHook` (sub_8264C308), `SetSamplerStateHook` (sub_8264D3B8).

renut's Direct3D_CreateDevice address, `0x82D07C58`, is a label inside a max-value loop in
`sub_82D07C18` (`if (cr6.gt) goto loc_82D07C58; r28 = r11;`), so the device hook has never been
entered: the guest runs its own Direct3D code with nothing intercepting it. That is why the HUD reads
`0 draws, 0 clears, presents: 0` - those counters sit inside hooks that cannot be reached, so they
cannot move whatever the guest does.

The offsets are not random: most shifted targets sit inside a function within 1 KiB of its start,
median 0xA0 past it, maximum 0x8F8. This is a table that was only partly re-derived for this build,
not one copied from another title.

## The four reachable hooks

| target | hook | source |
| --- | --- | --- |
| `sub_82D147F0` | `BlockOnFence_hook` | device.cpp |
| `sub_8264BEC0` | `GetRenderStateHook` | state.cpp |
| `sub_8264C308` | `SetRenderStateHook` | state.cpp |
| `sub_8264D3B8` | `SetSamplerStateHook` | state.cpp |

## Exact entries that nothing calls

| target | hook | source |
| --- | --- | --- |
| `sub_82655DD8` | `D3DVolumeTexture_GetVolumeLevel_hook` | resource.cpp |
| `sub_8264D910` | `D3DDevice_GetDepthStencilSurface_hook` | state.cpp |
| `sub_8264CA00` | `GetRenderStateHook` | state.cpp |
| `sub_8264D1A8` | `GetSamplerStateHook` | state.cpp |
| `sub_8264CAF0` | `SetRenderStateHook` | state.cpp |
| `sub_8264CCB8` | `SetRenderStateHook` | state.cpp |
| `sub_8264D100` | `SetSamplerStateHook` | state.cpp |
| `sub_8264D7E0` | `SetSamplerStateHook` | state.cpp |

## Every resolvable target

`offset` is the distance from the nearest function start at or below the hooked address.
`enclosing called` says whether the generated code calls that enclosing function.

| target | hook | source | status | enclosing | enclosing called |
| --- | --- | --- | --- | --- | --- |
| `sub_82D147F0` | `BlockOnFence_hook` | device.cpp | function entry | - | yes |
| `sub_82655DD8` | `D3DVolumeTexture_GetVolumeLevel_hook` | resource.cpp | function entry | - | no |
| `sub_8264D910` | `D3DDevice_GetDepthStencilSurface_hook` | state.cpp | function entry | - | no |
| `sub_8264BEC0` | `GetRenderStateHook` | state.cpp | function entry | - | yes |
| `sub_8264CA00` | `GetRenderStateHook` | state.cpp | function entry | - | no |
| `sub_8264D1A8` | `GetSamplerStateHook` | state.cpp | function entry | - | no |
| `sub_8264C308` | `SetRenderStateHook` | state.cpp | function entry | - | yes |
| `sub_8264CAF0` | `SetRenderStateHook` | state.cpp | function entry | - | no |
| `sub_8264CCB8` | `SetRenderStateHook` | state.cpp | function entry | - | no |
| `sub_8264D100` | `SetSamplerStateHook` | state.cpp | function entry | - | no |
| `sub_8264D3B8` | `SetSamplerStateHook` | state.cpp | function entry | - | yes |
| `sub_8264D7E0` | `SetSamplerStateHook` | state.cpp | function entry | - | no |
| `sub_82D14A08` | `AllocateInlineData_hook` | device.cpp | offset 0x70 | `sub_82D14998` | yes |
| `sub_82D15E58` | `BeginRingBig_hook` | device.cpp | offset 0xA0 | `sub_82D15DB8` | yes |
| `sub_82A11158` | `BeginRingManual_hook` | device.cpp | offset 0x328 | `sub_82A10E30` | yes |
| `sub_82D07318` | `CBlocker_Check_hook` | device.cpp | offset 0x130 | `sub_82D071E8` | yes |
| `sub_8264E0D8` | `D3DDevice_AcquireThreadOwnership_hook` | device.cpp | offset 0x408 | `sub_8264DCD0` | no |
| `sub_8264E068` | `D3DDevice_AddRef_hook` | device.cpp | offset 0x398 | `sub_8264DCD0` | no |
| `sub_82657CB0` | `D3DDevice_BeginCommandBuffer_hook` | device.cpp | offset 0xB0 | `sub_82657C00` | yes |
| `sub_82D148C0` | `D3DDevice_BlockOnFence_hook` | device.cpp | offset 0xB0 | `sub_82D14810` | yes |
| `sub_826582A0` | `D3DDevice_EndCommandBuffer_hook` | device.cpp | offset 0x80 | `sub_82658220` | yes |
| `sub_82658948` | `D3DDevice_GetDeviceCaps_hook` | device.cpp | offset 0x80 | `sub_826588C8` | no |
| `sub_82658960` | `D3DDevice_GetDisplayMode_hook` | device.cpp | offset 0x98 | `sub_826588C8` | no |
| `sub_82D15F48` | `D3DDevice_InsertCallback_hook` | device.cpp | offset 0x190 | `sub_82D15DB8` | yes |
| `sub_8264E118` | `D3DDevice_ReleaseThreadOwnership_hook` | device.cpp | offset 0x448 | `sub_8264DCD0` | no |
| `sub_82D07698` | `D3DDevice_Release_hook` | device.cpp | offset 0x78 | `sub_82D07620` | yes |
| `sub_8264D948` | `D3DDevice_SetGammaRamp_hook` | device.cpp | offset 0x8 | `sub_8264D940` | no |
| `sub_82D15FA0` | `D3DDevice_SetRingBufferParameters_hook` | device.cpp | offset 0x8 | `sub_82D15F98` | yes |
| `sub_82D172F8` | `D3DDevice_Swap_hook` | device.cpp | offset 0x2E0 | `sub_82D17018` | yes |
| `sub_82654D50` | `D3DResource_GetDevice_hook` | device.cpp | offset 0x8 | `sub_82654D48` | no |
| `sub_82B6BF60` | `D3D_IsFusion_hook` | device.cpp | offset 0xA0 | `sub_82B6BEC0` | yes |
| `sub_82D07C58` | `Direct3D_CreateDevice_hook` | device.cpp | offset 0x40 | `sub_82D07C18` | yes |
| `sub_82D15D58` | `IsFencePending_hook` | device.cpp | offset 0x620 | `sub_82D15738` | yes |
| `sub_82D15890` | `KickOffSegment_hook` | device.cpp | offset 0x158 | `sub_82D15738` | yes |
| `sub_82D15C18` | `KickOff_hook` | device.cpp | offset 0x4E0 | `sub_82D15738` | yes |
| `sub_82D145C0` | `RingBufferDeviceAllocate_hook` | device.cpp | offset 0x30 | `sub_82D14590` | yes |
| `sub_82D22DD8` | `D3DDevice_BeginTiling_hook` | draw.cpp | offset 0x30 | `sub_82D22DA8` | no |
| `sub_82D12DD0` | `D3DDevice_BeginVertices_hook` | draw.cpp | offset 0x180 | `sub_82D12C50` | yes |
| `sub_82D18CB8` | `D3DDevice_ClearF_hook` | draw.cpp | offset 0xB0 | `sub_82D18C08` | yes |
| `sub_82D13818` | `D3DDevice_DrawIndexedVerticesUP_hook` | draw.cpp | offset 0xA8 | `sub_82D13770` | yes |
| `sub_82D13CD0` | `D3DDevice_DrawIndexedVertices_hook` | draw.cpp | offset 0xF0 | `sub_82D13BE0` | yes |
| `sub_82D13290` | `D3DDevice_DrawVerticesUP_hook` | draw.cpp | offset 0x90 | `sub_82D13200` | yes |
| `sub_82D138B8` | `D3DDevice_DrawVertices_hook` | draw.cpp | offset 0x18 | `sub_82D138A0` | yes |
| `sub_82D23148` | `D3DDevice_EndTiling_hook` | draw.cpp | offset 0x50 | `sub_82D230F8` | yes |
| `sub_82654778` | `D3DDevice_Present_hook` | draw.cpp | offset 0x110 | `sub_82654668` | yes |
| `sub_82D2C598` | `D3DDevice_Resolve_hook` | draw.cpp | offset 0x518 | `sub_82D2C080` | yes |
| `sub_82655DA0` | `D3DArrayTexture_GetArraySize_hook` | resource.cpp | offset 0x28 | `sub_82655D78` | no |
| `sub_82655DB0` | `D3DArrayTexture_LockRect_hook` | resource.cpp | offset 0x38 | `sub_82655D78` | no |
| `sub_82655D88` | `D3DArrayTexture_UnlockRect_hook` | resource.cpp | offset 0x10 | `sub_82655D78` | no |
| `sub_82655CD0` | `D3DCubeTexture_GetCubeMapSurface_hook` | resource.cpp | offset 0x4A0 | `sub_82655830` | no |
| `sub_82654EE0` | `D3DDevice_CreateIndexBuffer_hook` | resource.cpp | offset 0x18 | `sub_82654EC8` | yes |
| `sub_82655FE8` | `D3DDevice_CreateSurface_hook` | resource.cpp | offset 0x168 | `sub_82655E80` | no |
| `sub_82655EC8` | `D3DDevice_CreateTexture_hook` | resource.cpp | offset 0x48 | `sub_82655E80` | no |
| `sub_82654DB8` | `D3DDevice_CreateVertexBuffer_hook` | resource.cpp | offset 0x20 | `sub_82654D98` | no |
| `sub_82654F90` | `D3DIndexBuffer_Lock_hook` | resource.cpp | offset 0xC8 | `sub_82654EC8` | yes |
| `sub_82655EA8` | `D3DLineTexture_LockRect_hook` | resource.cpp | offset 0x28 | `sub_82655E80` | no |
| `sub_82656150` | `D3DSurface_LockRect_hook` | resource.cpp | offset 0x28 | `sub_82656128` | yes |
| `sub_826561E0` | `D3DSurface_UnlockRect_hook` | resource.cpp | offset 0x10 | `sub_826561D0` | yes |
| `sub_82654E80` | `D3DVertexBuffer_Lock_hook` | resource.cpp | offset 0x40 | `sub_82654E40` | no |
| `sub_82654ED0` | `D3DVertexBuffer_Unlock_hook` | resource.cpp | offset 0x8 | `sub_82654EC8` | yes |
| `sub_82656178` | `D3DVolume_GetDesc_hook` | resource.cpp | offset 0x50 | `sub_82656128` | yes |
| `sub_826561C0` | `D3DVolume_LockBox_hook` | resource.cpp | offset 0x98 | `sub_82656128` | yes |
| `sub_82655908` | `D3D_Lock2DSurface_hook` | resource.cpp | offset 0xD8 | `sub_82655830` | no |
| `sub_826559A0` | `D3D_Lock3DSurface_hook` | resource.cpp | offset 0x170 | `sub_82655830` | no |
| `sub_82655EA0` | `D3D_Lock3DSurface_hook` | resource.cpp | offset 0x20 | `sub_82655E80` | no |
| `sub_82655838` | `D3D_LockSurface_hook` | resource.cpp | offset 0x8 | `sub_82655830` | no |
| `sub_82654C28` | `D3D_UnlockResource_hook` | resource.cpp | offset 0x80 | `sub_82654BA8` | yes |
| `sub_82D0D8C8` | `FnxfXiiiLrResourceDestroy_hook` | resource.cpp | offset 0x70 | `sub_82D0D858` | yes |
| `sub_82655CC8` | `Get2DSurfaceDesc` | resource.cpp | offset 0x498 | `sub_82655830` | no |
| `sub_82655738` | `Get3DSurfaceDesc` | resource.cpp | offset 0x620 | `sub_82655118` | no |
| `sub_82655DD0` | `Get3DSurfaceDesc` | resource.cpp | offset 0x8 | `sub_82655DC8` | no |
| `sub_82655540` | `GetGpuTextureDimensions_hook` | resource.cpp | offset 0x428 | `sub_82655118` | no |
| `sub_826554B8` | `GetMaxMipLevels_hook` | resource.cpp | offset 0x3A0 | `sub_82655118` | no |
| `sub_826555E0` | `GetMipTailLevelOffsetCoords_hook` | resource.cpp | offset 0x4C8 | `sub_82655118` | no |
| `sub_82654968` | `LockResource_hook` | resource.cpp | offset 0x90 | `sub_826548D8` | no |
| `sub_8264E6A8` | `D3DDevice_CreatePixelShader_hook` | shader.cpp | offset 0x50 | `sub_8264E658` | yes |
| `sub_826C8140` | `D3DDevice_CreateVertexDeclaration_hook` | shader.cpp | offset 0x28 | `sub_826C8118` | yes |
| `sub_8264E8B0` | `D3DDevice_CreateVertexShader_hook` | shader.cpp | offset 0xD0 | `sub_8264E7E0` | yes |
| `sub_82657048` | `D3DVertexShader_Bind_hook` | shader.cpp | offset 0x100 | `sub_82656F48` | no |
| `sub_82657488` | `D3DDevice_BlockUntilIdle_hook` | state.cpp | offset 0x128 | `sub_82657360` | yes |
| `sub_826561F8` | `D3DDevice_EndIndexedVertices_hook` | state.cpp | offset 0x28 | `sub_826561D0` | yes |
| `sub_8264D8D0` | `D3DDevice_GetRenderTarget_hook` | state.cpp | offset 0x40 | `sub_8264D890` | no |
| `sub_8264D840` | `D3DDevice_GetStreamSource_hook` | state.cpp | offset 0x10 | `sub_8264D830` | no |
| `sub_8264DAE8` | `D3DDevice_SetClipPlane_hook` | state.cpp | offset 0x30 | `sub_8264DAB8` | no |
| `sub_82658678` | `D3DDevice_SetCommandBufferPredication_hook` | state.cpp | offset 0x208 | `sub_82658470` | no |
| `sub_8264E5C8` | `D3DDevice_SetPixelShaderConstantI_hook` | state.cpp | offset 0x8F8 | `sub_8264DCD0` | no |
| `sub_8264D8C8` | `D3DDevice_SetRenderTarget_hook` | state.cpp | offset 0x38 | `sub_8264D890` | no |
| `sub_82658988` | `D3DDevice_SetScreenExtentQueryMode_hook` | state.cpp | offset 0x20 | `sub_82658968` | no |
| `sub_82B96538` | `D3DDevice_SetTexture_hook` | state.cpp | offset 0x70 | `sub_82B964C8` | yes |
| `sub_8264DB38` | `D3DDevice_SetVertexFetchConstant_hook` | state.cpp | offset 0x80 | `sub_8264DAB8` | no |
| `sub_8264E570` | `D3DDevice_SetVertexShaderConstantI_hook` | state.cpp | offset 0x8A0 | `sub_8264DCD0` | no |
| `sub_8264E1A8` | `D3DDevice_UnsetAll_hook` | state.cpp | offset 0x4D8 | `sub_8264DCD0` | no |
| `sub_8264E2C0` | `D3D_CleanupGprAllocationSetup_hook` | state.cpp | offset 0x5F0 | `sub_8264DCD0` | no |
| `sub_8264E128` | `D3D_InvalidateConstants_hook` | state.cpp | offset 0x458 | `sub_8264DCD0` | no |
| `sub_8264BE78` | `GetRenderStateHook` | state.cpp | offset 0x68 | `sub_8264BE10` | no |
| `sub_8264BE88` | `GetRenderStateHook` | state.cpp | offset 0x78 | `sub_8264BE10` | no |
| `sub_8264BED0` | `GetRenderStateHook` | state.cpp | offset 0x10 | `sub_8264BEC0` | yes |
| `sub_8264BEE0` | `GetRenderStateHook` | state.cpp | offset 0x20 | `sub_8264BEC0` | yes |
| `sub_8264BEF0` | `GetRenderStateHook` | state.cpp | offset 0x30 | `sub_8264BEC0` | yes |
| `sub_8264BF00` | `GetRenderStateHook` | state.cpp | offset 0x40 | `sub_8264BEC0` | yes |
| `sub_8264BF10` | `GetRenderStateHook` | state.cpp | offset 0x50 | `sub_8264BEC0` | yes |
| `sub_8264BF20` | `GetRenderStateHook` | state.cpp | offset 0x60 | `sub_8264BEC0` | yes |
| `sub_8264BF30` | `GetRenderStateHook` | state.cpp | offset 0x70 | `sub_8264BEC0` | yes |
| `sub_8264BF40` | `GetRenderStateHook` | state.cpp | offset 0x80 | `sub_8264BEC0` | yes |
| `sub_8264BF88` | `GetRenderStateHook` | state.cpp | offset 0xC8 | `sub_8264BEC0` | yes |
| `sub_8264BFD8` | `GetRenderStateHook` | state.cpp | offset 0x118 | `sub_8264BEC0` | yes |
| `sub_8264BFE8` | `GetRenderStateHook` | state.cpp | offset 0x128 | `sub_8264BEC0` | yes |
| `sub_8264C088` | `GetRenderStateHook` | state.cpp | offset 0x8 | `sub_8264C080` | no |
| `sub_8264C0D8` | `GetRenderStateHook` | state.cpp | offset 0x58 | `sub_8264C080` | no |
| `sub_8264C130` | `GetRenderStateHook` | state.cpp | offset 0xB0 | `sub_8264C080` | no |
| `sub_8264C178` | `GetRenderStateHook` | state.cpp | offset 0xF8 | `sub_8264C080` | no |
| `sub_8264C1A0` | `GetRenderStateHook` | state.cpp | offset 0x120 | `sub_8264C080` | no |
| `sub_8264C1B0` | `GetRenderStateHook` | state.cpp | offset 0x130 | `sub_8264C080` | no |
| `sub_8264C1F8` | `GetRenderStateHook` | state.cpp | offset 0x178 | `sub_8264C080` | no |
| `sub_8264C228` | `GetRenderStateHook` | state.cpp | offset 0x1A8 | `sub_8264C080` | no |
| `sub_8264C258` | `GetRenderStateHook` | state.cpp | offset 0x10 | `sub_8264C248` | yes |
| `sub_8264C290` | `GetRenderStateHook` | state.cpp | offset 0x48 | `sub_8264C248` | yes |
| `sub_8264C2C8` | `GetRenderStateHook` | state.cpp | offset 0x10 | `sub_8264C2B8` | no |
| `sub_8264C2F8` | `GetRenderStateHook` | state.cpp | offset 0x40 | `sub_8264C2B8` | no |
| `sub_8264C328` | `GetRenderStateHook` | state.cpp | offset 0x20 | `sub_8264C308` | yes |
| `sub_8264C360` | `GetRenderStateHook` | state.cpp | offset 0x58 | `sub_8264C308` | yes |
| `sub_8264C398` | `GetRenderStateHook` | state.cpp | offset 0x20 | `sub_8264C378` | yes |
| `sub_8264C3C8` | `GetRenderStateHook` | state.cpp | offset 0x50 | `sub_8264C378` | yes |
| `sub_8264C3F0` | `GetRenderStateHook` | state.cpp | offset 0x78 | `sub_8264C378` | yes |
| `sub_8264C410` | `GetRenderStateHook` | state.cpp | offset 0x98 | `sub_8264C378` | yes |
| `sub_8264C430` | `GetRenderStateHook` | state.cpp | offset 0xB8 | `sub_8264C378` | yes |
| `sub_8264C450` | `GetRenderStateHook` | state.cpp | offset 0xD8 | `sub_8264C378` | yes |
| `sub_8264C470` | `GetRenderStateHook` | state.cpp | offset 0xF8 | `sub_8264C378` | yes |
| `sub_8264C490` | `GetRenderStateHook` | state.cpp | offset 0x118 | `sub_8264C378` | yes |
| `sub_8264C498` | `GetRenderStateHook` | state.cpp | offset 0x120 | `sub_8264C378` | yes |
| `sub_8264C4B8` | `GetRenderStateHook` | state.cpp | offset 0x18 | `sub_8264C4A0` | no |
| `sub_8264C568` | `GetRenderStateHook` | state.cpp | offset 0xC8 | `sub_8264C4A0` | no |
| `sub_8264C588` | `GetRenderStateHook` | state.cpp | offset 0xE8 | `sub_8264C4A0` | no |
| `sub_8264C5B8` | `GetRenderStateHook` | state.cpp | offset 0x118 | `sub_8264C4A0` | no |
| `sub_8264C5E0` | `GetRenderStateHook` | state.cpp | offset 0x140 | `sub_8264C4A0` | no |
| `sub_8264C5E8` | `GetRenderStateHook` | state.cpp | offset 0x148 | `sub_8264C4A0` | no |
| `sub_8264C628` | `GetRenderStateHook` | state.cpp | offset 0x188 | `sub_8264C4A0` | no |
| `sub_8264C668` | `GetRenderStateHook` | state.cpp | offset 0x1C8 | `sub_8264C4A0` | no |
| `sub_8264C6A8` | `GetRenderStateHook` | state.cpp | offset 0x208 | `sub_8264C4A0` | no |
| `sub_8264C6B8` | `GetRenderStateHook` | state.cpp | offset 0x218 | `sub_8264C4A0` | no |
| `sub_8264C710` | `GetRenderStateHook` | state.cpp | offset 0x270 | `sub_8264C4A0` | no |
| `sub_8264C760` | `GetRenderStateHook` | state.cpp | offset 0x2C0 | `sub_8264C4A0` | no |
| `sub_8264C770` | `GetRenderStateHook` | state.cpp | offset 0x2D0 | `sub_8264C4A0` | no |
| `sub_8264C9E0` | `GetRenderStateHook` | state.cpp | offset 0x40 | `sub_8264C9A0` | no |
| `sub_8264C9F0` | `GetRenderStateHook` | state.cpp | offset 0x50 | `sub_8264C9A0` | no |
| `sub_8264CA10` | `GetRenderStateHook` | state.cpp | offset 0x10 | `sub_8264CA00` | no |
| `sub_8264CA20` | `GetRenderStateHook` | state.cpp | offset 0x20 | `sub_8264CA00` | no |
| `sub_8264CA30` | `GetRenderStateHook` | state.cpp | offset 0x30 | `sub_8264CA00` | no |
| `sub_8264CA40` | `GetRenderStateHook` | state.cpp | offset 0x40 | `sub_8264CA00` | no |
| `sub_8264CA50` | `GetRenderStateHook` | state.cpp | offset 0x8 | `sub_8264CA48` | no |
| `sub_8264CA60` | `GetRenderStateHook` | state.cpp | offset 0x8 | `sub_8264CA58` | no |
| `sub_8264CA70` | `GetRenderStateHook` | state.cpp | offset 0x8 | `sub_8264CA68` | no |
| `sub_8264CA80` | `GetRenderStateHook` | state.cpp | offset 0x8 | `sub_8264CA78` | yes |
| `sub_8264CA90` | `GetRenderStateHook` | state.cpp | offset 0x8 | `sub_8264CA88` | no |
| `sub_8264CAA0` | `GetRenderStateHook` | state.cpp | offset 0x18 | `sub_8264CA88` | no |
| `sub_8264CAB0` | `GetRenderStateHook` | state.cpp | offset 0x28 | `sub_8264CA88` | no |
| `sub_8264CAC0` | `GetRenderStateHook` | state.cpp | offset 0x38 | `sub_8264CA88` | no |
| `sub_8264CAD0` | `GetRenderStateHook` | state.cpp | offset 0x48 | `sub_8264CA88` | no |
| `sub_8264CAE0` | `GetRenderStateHook` | state.cpp | offset 0x58 | `sub_8264CA88` | no |
| `sub_8264CB80` | `GetRenderStateHook` | state.cpp | offset 0x90 | `sub_8264CAF0` | no |
| `sub_8264CC18` | `GetRenderStateHook` | state.cpp | offset 0x128 | `sub_8264CAF0` | no |
| `sub_8264CCB0` | `GetRenderStateHook` | state.cpp | offset 0x1C0 | `sub_8264CAF0` | no |
| `sub_8264CD48` | `GetRenderStateHook` | state.cpp | offset 0x90 | `sub_8264CCB8` | no |
| `sub_8264CD78` | `GetRenderStateHook` | state.cpp | offset 0xC0 | `sub_8264CCB8` | no |
| `sub_8264CDB0` | `GetRenderStateHook` | state.cpp | offset 0xF8 | `sub_8264CCB8` | no |
| `sub_8264CDE8` | `GetRenderStateHook` | state.cpp | offset 0x130 | `sub_8264CCB8` | no |
| `sub_8264CE20` | `GetRenderStateHook` | state.cpp | offset 0x168 | `sub_8264CCB8` | no |
| `sub_8264CE50` | `GetRenderStateHook` | state.cpp | offset 0x198 | `sub_8264CCB8` | no |
| `sub_8264CE80` | `GetRenderStateHook` | state.cpp | offset 0x1C8 | `sub_8264CCB8` | no |
| `sub_8264CEA8` | `GetRenderStateHook` | state.cpp | offset 0x1F0 | `sub_8264CCB8` | no |
| `sub_8264CED8` | `GetRenderStateHook` | state.cpp | offset 0x220 | `sub_8264CCB8` | no |
| `sub_8264CF18` | `GetRenderStateHook` | state.cpp | offset 0x260 | `sub_8264CCB8` | no |
| `sub_8264CF48` | `GetRenderStateHook` | state.cpp | offset 0x290 | `sub_8264CCB8` | no |
| `sub_8264CF70` | `GetRenderStateHook` | state.cpp | offset 0x2B8 | `sub_8264CCB8` | no |
| `sub_8264CFA0` | `GetRenderStateHook` | state.cpp | offset 0x2E8 | `sub_8264CCB8` | no |
| `sub_8264CFC8` | `GetRenderStateHook` | state.cpp | offset 0x310 | `sub_8264CCB8` | no |
| `sub_8264CFD8` | `GetRenderStateHook` | state.cpp | offset 0x320 | `sub_8264CCB8` | no |
| `sub_8264D008` | `GetRenderStateHook` | state.cpp | offset 0x350 | `sub_8264CCB8` | no |
| `sub_8264D038` | `GetRenderStateHook` | state.cpp | offset 0x380 | `sub_8264CCB8` | no |
| `sub_8264D068` | `GetRenderStateHook` | state.cpp | offset 0x3B0 | `sub_8264CCB8` | no |
| `sub_8264D090` | `GetRenderStateHook` | state.cpp | offset 0x10 | `sub_8264D080` | yes |
| `sub_8264D0A0` | `GetRenderStateHook` | state.cpp | offset 0x20 | `sub_8264D080` | yes |
| `sub_8264D0B8` | `GetRenderStateHook` | state.cpp | offset 0x38 | `sub_8264D080` | yes |
| `sub_8264D0C8` | `GetSamplerStateHook` | state.cpp | offset 0x48 | `sub_8264D080` | yes |
| `sub_8264D198` | `GetSamplerStateHook` | state.cpp | offset 0x98 | `sub_8264D100` | no |
| `sub_8264D270` | `GetSamplerStateHook` | state.cpp | offset 0x28 | `sub_8264D248` | yes |
| `sub_8264D280` | `GetSamplerStateHook` | state.cpp | offset 0x38 | `sub_8264D248` | yes |
| `sub_8264D330` | `GetSamplerStateHook` | state.cpp | offset 0x28 | `sub_8264D308` | no |
| `sub_8264D3A8` | `GetSamplerStateHook` | state.cpp | offset 0xA0 | `sub_8264D308` | no |
| `sub_8264D418` | `GetSamplerStateHook` | state.cpp | offset 0x60 | `sub_8264D3B8` | yes |
| `sub_8264D4C0` | `GetSamplerStateHook` | state.cpp | offset 0x90 | `sub_8264D430` | no |
| `sub_8264D500` | `GetSamplerStateHook` | state.cpp | offset 0xD0 | `sub_8264D430` | no |
| `sub_8264D580` | `GetSamplerStateHook` | state.cpp | offset 0x150 | `sub_8264D430` | no |
| `sub_8264D5E0` | `GetSamplerStateHook` | state.cpp | offset 0x40 | `sub_8264D5A0` | yes |
| `sub_8264D600` | `GetSamplerStateHook` | state.cpp | offset 0x60 | `sub_8264D5A0` | yes |
| `sub_8264D618` | `GetSamplerStateHook` | state.cpp | offset 0x78 | `sub_8264D5A0` | yes |
| `sub_8264D668` | `GetSamplerStateHook` | state.cpp | offset 0xC8 | `sub_8264D5A0` | yes |
| `sub_8264D6C0` | `GetSamplerStateHook` | state.cpp | offset 0x120 | `sub_8264D5A0` | yes |
| `sub_8264D718` | `GetSamplerStateHook` | state.cpp | offset 0x50 | `sub_8264D6C8` | yes |
| `sub_8264D770` | `GetSamplerStateHook` | state.cpp | offset 0x10 | `sub_8264D760` | no |
| `sub_8264D7C8` | `GetSamplerStateHook` | state.cpp | offset 0x18 | `sub_8264D7B0` | no |
| `sub_8264D828` | `GetSamplerStateHook` | state.cpp | offset 0x48 | `sub_8264D7E0` | no |
| `sub_8264BE98` | `SetRenderStateHook` | state.cpp | offset 0x88 | `sub_8264BE10` | no |
| `sub_8264BF50` | `SetRenderStateHook` | state.cpp | offset 0x90 | `sub_8264BEC0` | yes |
| `sub_8264BFB8` | `SetRenderStateHook` | state.cpp | offset 0xF8 | `sub_8264BEC0` | yes |
| `sub_8264C060` | `SetRenderStateHook` | state.cpp | offset 0x1A0 | `sub_8264BEC0` | yes |
| `sub_8264C098` | `SetRenderStateHook` | state.cpp | offset 0x18 | `sub_8264C080` | no |
| `sub_8264C110` | `SetRenderStateHook` | state.cpp | offset 0x90 | `sub_8264C080` | no |
| `sub_8264C140` | `SetRenderStateHook` | state.cpp | offset 0xC0 | `sub_8264C080` | no |
| `sub_8264C180` | `SetRenderStateHook` | state.cpp | offset 0x100 | `sub_8264C080` | no |
| `sub_8264C1C0` | `SetRenderStateHook` | state.cpp | offset 0x140 | `sub_8264C080` | no |
| `sub_8264C200` | `SetRenderStateHook` | state.cpp | offset 0x180 | `sub_8264C080` | no |
| `sub_8264C238` | `SetRenderStateHook` | state.cpp | offset 0x1B8 | `sub_8264C080` | no |
| `sub_8264C268` | `SetRenderStateHook` | state.cpp | offset 0x20 | `sub_8264C248` | yes |
| `sub_8264C2A0` | `SetRenderStateHook` | state.cpp | offset 0x58 | `sub_8264C248` | yes |
| `sub_8264C2D8` | `SetRenderStateHook` | state.cpp | offset 0x20 | `sub_8264C2B8` | no |
| `sub_8264C338` | `SetRenderStateHook` | state.cpp | offset 0x30 | `sub_8264C308` | yes |
| `sub_8264C370` | `SetRenderStateHook` | state.cpp | offset 0x68 | `sub_8264C308` | yes |
| `sub_8264C3A8` | `SetRenderStateHook` | state.cpp | offset 0x30 | `sub_8264C378` | yes |
| `sub_8264C3D8` | `SetRenderStateHook` | state.cpp | offset 0x60 | `sub_8264C378` | yes |
| `sub_8264C3F8` | `SetRenderStateHook` | state.cpp | offset 0x80 | `sub_8264C378` | yes |
| `sub_8264C418` | `SetRenderStateHook` | state.cpp | offset 0xA0 | `sub_8264C378` | yes |
| `sub_8264C438` | `SetRenderStateHook` | state.cpp | offset 0xC0 | `sub_8264C378` | yes |
| `sub_8264C458` | `SetRenderStateHook` | state.cpp | offset 0xE0 | `sub_8264C378` | yes |
| `sub_8264C478` | `SetRenderStateHook` | state.cpp | offset 0x100 | `sub_8264C378` | yes |
| `sub_8264C4A8` | `SetRenderStateHook` | state.cpp | offset 0x8 | `sub_8264C4A0` | no |
| `sub_8264C4C0` | `SetRenderStateHook` | state.cpp | offset 0x20 | `sub_8264C4A0` | no |
| `sub_8264C598` | `SetRenderStateHook` | state.cpp | offset 0xF8 | `sub_8264C4A0` | no |
| `sub_8264C5C8` | `SetRenderStateHook` | state.cpp | offset 0x128 | `sub_8264C4A0` | no |
| `sub_8264C5F0` | `SetRenderStateHook` | state.cpp | offset 0x150 | `sub_8264C4A0` | no |
| `sub_8264C630` | `SetRenderStateHook` | state.cpp | offset 0x190 | `sub_8264C4A0` | no |
| `sub_8264C670` | `SetRenderStateHook` | state.cpp | offset 0x1D0 | `sub_8264C4A0` | no |
| `sub_8264C6B0` | `SetRenderStateHook` | state.cpp | offset 0x210 | `sub_8264C4A0` | no |
| `sub_8264C6C0` | `SetRenderStateHook` | state.cpp | offset 0x220 | `sub_8264C4A0` | no |
| `sub_8264C720` | `SetRenderStateHook` | state.cpp | offset 0x280 | `sub_8264C4A0` | no |
| `sub_8264C780` | `SetRenderStateHook` | state.cpp | offset 0x2E0 | `sub_8264C4A0` | no |
| `sub_8264C7A0` | `SetRenderStateHook` | state.cpp | offset 0x300 | `sub_8264C4A0` | no |
| `sub_8264C7C8` | `SetRenderStateHook` | state.cpp | offset 0x328 | `sub_8264C4A0` | no |
| `sub_8264C7F0` | `SetRenderStateHook` | state.cpp | offset 0x350 | `sub_8264C4A0` | no |
| `sub_8264C818` | `SetRenderStateHook` | state.cpp | offset 0x378 | `sub_8264C4A0` | no |
| `sub_8264C840` | `SetRenderStateHook` | state.cpp | offset 0x3A0 | `sub_8264C4A0` | no |
| `sub_8264C868` | `SetRenderStateHook` | state.cpp | offset 0x3C8 | `sub_8264C4A0` | no |
| `sub_8264C890` | `SetRenderStateHook` | state.cpp | offset 0x3F0 | `sub_8264C4A0` | no |
| `sub_8264C8B0` | `SetRenderStateHook` | state.cpp | offset 0x410 | `sub_8264C4A0` | no |
| `sub_8264C8D0` | `SetRenderStateHook` | state.cpp | offset 0x430 | `sub_8264C4A0` | no |
| `sub_8264C8F8` | `SetRenderStateHook` | state.cpp | offset 0x458 | `sub_8264C4A0` | no |
| `sub_8264C920` | `SetRenderStateHook` | state.cpp | offset 0x20 | `sub_8264C900` | no |
| `sub_8264C948` | `SetRenderStateHook` | state.cpp | offset 0x48 | `sub_8264C900` | no |
| `sub_8264C970` | `SetRenderStateHook` | state.cpp | offset 0x20 | `sub_8264C950` | no |
| `sub_8264C998` | `SetRenderStateHook` | state.cpp | offset 0x48 | `sub_8264C950` | no |
| `sub_8264C9C0` | `SetRenderStateHook` | state.cpp | offset 0x20 | `sub_8264C9A0` | no |
| `sub_8264CB88` | `SetRenderStateHook` | state.cpp | offset 0x98 | `sub_8264CAF0` | no |
| `sub_8264CC20` | `SetRenderStateHook` | state.cpp | offset 0x130 | `sub_8264CAF0` | no |
| `sub_8264CD50` | `SetRenderStateHook` | state.cpp | offset 0x98 | `sub_8264CCB8` | no |
| `sub_8264CD88` | `SetRenderStateHook` | state.cpp | offset 0xD0 | `sub_8264CCB8` | no |
| `sub_8264CDC0` | `SetRenderStateHook` | state.cpp | offset 0x108 | `sub_8264CCB8` | no |
| `sub_8264CDF8` | `SetRenderStateHook` | state.cpp | offset 0x140 | `sub_8264CCB8` | no |
| `sub_8264CE30` | `SetRenderStateHook` | state.cpp | offset 0x178 | `sub_8264CCB8` | no |
| `sub_8264CE60` | `SetRenderStateHook` | state.cpp | offset 0x1A8 | `sub_8264CCB8` | no |
| `sub_8264CE88` | `SetRenderStateHook` | state.cpp | offset 0x1D0 | `sub_8264CCB8` | no |
| `sub_8264CEB8` | `SetRenderStateHook` | state.cpp | offset 0x200 | `sub_8264CCB8` | no |
| `sub_8264CEF0` | `SetRenderStateHook` | state.cpp | offset 0x238 | `sub_8264CCB8` | no |
| `sub_8264CF20` | `SetRenderStateHook` | state.cpp | offset 0x268 | `sub_8264CCB8` | no |
| `sub_8264CF50` | `SetRenderStateHook` | state.cpp | offset 0x298 | `sub_8264CCB8` | no |
| `sub_8264CF78` | `SetRenderStateHook` | state.cpp | offset 0x2C0 | `sub_8264CCB8` | no |
| `sub_8264CFA8` | `SetRenderStateHook` | state.cpp | offset 0x2F0 | `sub_8264CCB8` | no |
| `sub_8264CFE8` | `SetRenderStateHook` | state.cpp | offset 0x330 | `sub_8264CCB8` | no |
| `sub_8264D018` | `SetRenderStateHook` | state.cpp | offset 0x360 | `sub_8264CCB8` | no |
| `sub_8264D048` | `SetRenderStateHook` | state.cpp | offset 0x390 | `sub_8264CCB8` | no |
| `sub_8264D078` | `SetRenderStateHook` | state.cpp | offset 0x3C0 | `sub_8264CCB8` | no |
| `sub_8264D098` | `SetRenderStateHook` | state.cpp | offset 0x18 | `sub_8264D080` | yes |
| `sub_8264D0A8` | `SetRenderStateHook` | state.cpp | offset 0x28 | `sub_8264D080` | yes |
| `sub_8264D1E0` | `SetSamplerStateHook` | state.cpp | offset 0x38 | `sub_8264D1A8` | no |
| `sub_8264D298` | `SetSamplerStateHook` | state.cpp | offset 0x50 | `sub_8264D248` | yes |
| `sub_8264D340` | `SetSamplerStateHook` | state.cpp | offset 0x38 | `sub_8264D308` | no |
| `sub_8264D460` | `SetSamplerStateHook` | state.cpp | offset 0x30 | `sub_8264D430` | no |
| `sub_8264D510` | `SetSamplerStateHook` | state.cpp | offset 0xE0 | `sub_8264D430` | no |
| `sub_8264D590` | `SetSamplerStateHook` | state.cpp | offset 0x160 | `sub_8264D430` | no |
| `sub_8264D630` | `SetSamplerStateHook` | state.cpp | offset 0x90 | `sub_8264D5A0` | yes |
| `sub_8264D680` | `SetSamplerStateHook` | state.cpp | offset 0xE0 | `sub_8264D5A0` | yes |
| `sub_8264D6D8` | `SetSamplerStateHook` | state.cpp | offset 0x10 | `sub_8264D6C8` | yes |
| `sub_8264D730` | `SetSamplerStateHook` | state.cpp | offset 0x68 | `sub_8264D6C8` | yes |
| `sub_8264D788` | `SetSamplerStateHook` | state.cpp | offset 0x28 | `sub_8264D760` | no |

## Below the first function start

These addresses have no defined function at or below them in the generated image, so nothing can be
said about them from the code alone: `sub_821ef890`, `sub_821fb6e0`, `sub_821fb718`, `sub_821fb7b0`, `sub_82205700`, `sub_82205a80`, `sub_82207680`, `sub_82207af8`, `sub_82207b90`, `sub_82207c28`, `sub_82207d48`, `sub_82208110`, `sub_822081a0`, `sub_822082a0`, `sub_822084f0`, `sub_82208720`, `sub_822088b0`, `sub_82208928`, `sub_8220c4e0`, `sub_8220ee38`, `sub_8221f5f8`, `sub_822208e8`, `sub_82220b20`, `sub_82221930`, `sub_82222888`, `sub_82222ea0`, `sub_82222f20`, `sub_82223178`, `sub_82223270`, `sub_82226380`, `sub_8222a408`, `sub_8222a690`, `sub_8222a718`, `sub_8222aa18`, `sub_8222f1b8`, `sub_8222f280`, `sub_8222f410`, `sub_8222f590`, `sub_82230090`, `sub_822307b8`, `sub_82230838`, `sub_822672b8`, `sub_822687d0`, `sub_82268810`, `sub_822693a0`, `sub_82269618`, `sub_8226e8e0`, `sub_82276ac0`, `sub_8227ab68`, `sub_8227aeb0`, `sub_8227af40`, `sub_8227d2d0`, `sub_82287d38`, `sub_82287e60`, `sub_822899d0`, `sub_8228e990`, `sub_8228f2f0`, `sub_8228f330`, `sub_8228f350`, `sub_8228f370`.

