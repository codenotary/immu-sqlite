<!-- SPDX-License-Identifier: BSD-2-Clause (the vendored files); this note: AGPL-3.0-only -->
# micro-ecc, vendored

ECDSA P-256 for signature verification (and test signing), chosen by the
owner on 2026-11-15 (plan, "Proof formats and verifier API").

- Upstream: https://github.com/kmackay/micro-ecc
- Version: tag `v1.2`, commit `541b3a78026420a3e369c4c9281c396b5e531113`
- Tarball: https://github.com/kmackay/micro-ecc/archive/refs/tags/v1.2.tar.gz,
  SHA-256 `52b694f3320a5f8354c09cc3e1aea0af977bc98f343f128ca184160bb5e2f21e`
  (recorded at download, 2026-11-15)
- Licence: BSD-2-Clause, `LICENSE.txt` (kept unchanged). These files are not
  AGPL-3.0-only and carry no SPDX line of ours; the BSD notice must ship with
  any binary that includes them.
- Only the portable C files are vendored; the AVR and ARM assembly files are
  left out. Build settings: secp256r1 only, `uECC_PLATFORM = uECC_arch_other`
  (no assembly), set in `src/immu_verify.c` before including `uECC.c`.
- Files are unmodified. SHA-256 per file:

```
e9db3217c2e8aacb2e1930004a9236b7502d4f0d44fd5796f45e3923f61eaeba  uECC.c
9d480aa6920155f68503064bebefb815a82aab318ab305efdcf04674d2a9cba7  uECC.h
a8ff7957855e6520674cad4bcaf8f3e752d40f6c3f7501915c3504c777be1e7a  uECC_vli.h
61bd255c0dca4c69dfc779cc5c1fe1cbff47039d4bb7f37578a88f63b7fca466  types.h
9e9d8d6771731dce2e084a4469d0dd2e9ac6245c8773766198a83f82d24b6313  curve-specific.inc
e0f036628b47fb7180bfaeb0903a41edbbcda8e1ef99098456eb3b1cdcb4531e  platform-specific.inc
ffd8b033d2df7568c25a98866bd92b1656f7da82d7f813c0b2eb85ec36611193  LICENSE.txt
```
