# FlatBuffers Schemas for `svpp_cache`

Generated C++ headers (`*_generated.h`) are checked into `libs/svpp_cache/include/svpp/cache/`
so standard builds only need the FlatBuffers header-only runtime and never require `flatc` at
build time.

## Regenerating Checked-In FlatBuffers Headers

Install `flatc` matching the pinned FlatBuffers version (`26.12.11`) and run from the `svpp`
repository root:

```bash
flatc --cpp --scoped-enums --filename-suffix _generated \
      -o libs/svpp_cache/include/svpp/cache \
      libs/svpp_cache/schemas/dep_manifest.fbs

flatc --cpp --scoped-enums --filename-suffix _generated \
      -o libs/svpp_cache/include/svpp/cache \
      libs/svpp_cache/schemas/primary_snapshot.fbs

flatc --cpp --scoped-enums --filename-suffix _generated \
      -o libs/svpp_cache/include/svpp/cache \
      libs/svpp_cache/schemas/ir_partition.fbs

flatc --cpp --scoped-enums --filename-suffix _generated \
      -o libs/svpp_cache/include/svpp/cache \
      libs/svpp_cache/schemas/derived_exec.fbs
```
