# The driver path, parked (2026-12-16)

What we learned, and why the driver is no longer the line of work.

## Staging and loading

- `/storage/emulated/0` is mounted **noexec** on this phone. A driver copied there can never be `dlopen`ed, whatever
  its name, soname or RUNPATH. The port now copies it into the app's own `files/` directory and loads it from there
  (`StageDriver` / `FindDriver` in `src/tw2_turnip.cpp`), and the log line `staged <source> -> <private> (<n> bytes)`
  is the proof it happened.
- adrenotools loads by the requested filename inside a namespace that searches only the driver directory and the app
  lib directory. Soname and RUNPATH are irrelevant; `DT_NEEDED` entries must be findable there. The pre-flight prints
  the resolved path and soname of what it is about to load.
- The ICD entry point was missing. An Android Vulkan ICD exports `vk_icdGetInstanceProcAddr`, not
  `vkGetInstanceProcAddr`; the port now falls back to it and prints the entry it found. With that, the loader stopped
  printing "falling back" and the chain became honest: the app loads the staged driver, gets a `VkInstance` and a
  `VkDevice` from it.

## Where it faulted

His `vulkan.purple.so` (Turnip, 18,869,912 bytes, md5 51fbc67108aa5462a5948b39321715fb) faulted after device creation,
one upload-ring init and one descriptor-set layout:

- signal 11, fault address `0x18`, pc in `libvulkan_freedreno.so`.
- The digest's `offset=0x9d2f4` was a **mapping-relative** number, not a module-relative one. The module's load base is
  its first mapping; the segment holding the pc is mapped 0x96000 above its file offset, so the real address is
  `0xA732F4`. `ReportModules` now prints the module base and the module-relative offset (and keeps the
  mapping-relative one beside it) so this cannot be misread again.
- `0xA732F4` resolves to `void tu_update_descriptor_sets<(chip)6>(...)` in `tu_descriptor_set.cc`, +0x500 into that
  function: the a6xx descriptor-set update, on the first write to the set.

## Why the driver is not the wall

The system driver crashes too, in the same place, and the cause is ours: `plume`'s `toVk()` had no case for
`RenderDescriptorRangeType::CONSTANT_BUFFER_DYNAMIC`, so every upload-ring constant set
(`renut_engine/gpu/render/upload_ring.cpp:108`) and the draw layout's sets 5-7 (`render/pipeline.cpp:1375`) were
created with `VK_DESCRIPTOR_TYPE_MAX_ENUM` (0x7FFFFFFF) as their descriptor type. Turnip does not validate
`descriptorType`: it keeps it, and dereferences it on the first write. Any driver may fault on that value, which is
what a second driver crashing in the same place looks like. Fixed in `renut_plume/plume_vulkan.cpp` (the missing
case, plus a guard that logs and binds an unmapped range type as a plain uniform buffer rather than handing it to the
driver).

The same driver runs other software on this phone, so the driver itself is not in question. Nothing further is being
spent on Turnip flags, offsets or his file.
