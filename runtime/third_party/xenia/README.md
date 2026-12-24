# Xenia GPU headers

`xenia/gpu/{ucode.h,xenos.h,registers.h,register_table.inc,texture_address.h}` come from
[Xenia](https://github.com/xenia-project/xenia) (BSD 3-clause, `LICENSE` here; `ucode.h` also carries the MIT notice of
Rob Clark's freedreno headers it derives from). They describe the Xenos hardware: microcode formats, register map,
texture and vertex fetch constants. `xenia/base/*.h` are small replacements for the Xenia base library, written for this
project. Nothing else of Xenia is used.
