# Immutable Local Shader Seed Cache

`MalumV3DMetal.bundle` maintains a per-process/per-sandbox writable shader cache in
`_CS_DARWIN_USER_CACHE_DIR/com.malum.MalumV3DMetal` (storing compiled V3D QPU binaries under
`MFV3DSC1` and translated render/compute AIR->NIR blobs under `WS-NIR-1`). Because App Sandbox
isolates each app's cache directory, every sandboxed app starts cold even when another process on
the same machine already compiled the exact same macOS framework shaders.

## Read-Only Fallback Architecture

- **Path:** `<MalumV3DMetal.bundle>/Contents/Resources/SeedCache/<lc_uuid_hex>/`
  - Every Metal-capable macOS sandbox (including Safari's GPU process, WindowServer,
    IconServicesAgent, System Settings, and Finder) already permits read-only access inside
    `/System/Library/Extensions/MalumV3DMetal.bundle`.
  - Directory name `<lc_uuid_hex>` is the 32-char lowercase hex `LC_UUID` of the loaded
    `MalumV3DMetal` binary, guaranteeing automatic invalidation whenever the plugin is rebuilt.
- **Security Invariants:**
  - Read-only fallback **only**: `disk_load_seed()` and `mf_air_cache_read()` open the seed
    directory and blobs with `O_NOFOLLOW`, require `st_uid == 0` (root) and `!(st.st_mode & 0022)`
    (non-group/world-writable), and verify full header magic, key match, bounds, and BLAKE3 checksum.
  - Writable overlay (`_CS_DARWIN_USER_CACHE_DIR`) is untouched; seed hits are kept in memory only
    and never duplicated into per-sandbox caches.
  - Zero Apple shader binaries are ever shipped or redistributed; zero sandbox entitlements change.

## Populating Locally on Your Machine

After booting and opening desktop apps on your Pi 5, harvest your own locally compiled shader cache
entries into the immutable seed store:

```bash
sudo tools/malum-shader-seed.sh --stage
```

The script copies up to 32 MiB of verified `MFV3DSC1` / `WS-NIR-1` blobs from local
`com.malum.MalumV3DMetal` caches into `/Library/Malum/ShaderSeed/<lc_uuid_hex>/` (owned by
`root:wheel`, mode `0555`/`0444`) and stages them read-only into
`/System/Library/Extensions/MalumV3DMetal.bundle/Contents/Resources/SeedCache/<lc_uuid_hex>/`.
