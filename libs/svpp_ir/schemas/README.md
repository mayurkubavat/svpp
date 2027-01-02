# FlatBuffers Schema for `svpp_ir`

The generated C++ header (`ir_pack_generated.h`) is checked into
`libs/svpp_ir/include/svpp/ir/` so standard builds only require the header-only
FlatBuffers runtime and never invoke `flatc` at build time.

## Regenerating the Checked-In FlatBuffers Header

Install `flatc` matching the pinned FlatBuffers version (`26.12.11`) and run from
the `svpp` repository root:

```bash
flatc --cpp --scoped-enums --filename-suffix _generated \
      -o libs/svpp_ir/include/svpp/ir \
      libs/svpp_ir/schemas/ir_pack.fbs
```
