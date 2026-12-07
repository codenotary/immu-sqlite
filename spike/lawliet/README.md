<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# spike/lawliet

Throwaway spike for a vector memory proposal. It stores a float16 vector
memory, in the style of lawliet's records, in an immu-sqlite ledgered table. It
then shows the following:

- **Row size.** Which embedding sizes fit in a row, float32 and float16, and what
  float16 changes in cosine scores and top-10 results.
- **Verified retrieval.** Each search hit is proven with `immu_verifiable_latest`
  and checked with `immu_verify_latest`.
- **Insert-time poisoning.** A poisoned insert is accepted and attributable.
- **File tampering.** Text and embedding bytes are patched directly in the file.
  The script reports what `immu_audit` and `immu_check` return, and what retrieval
  returns.
- **Cost.** A rough comparison against a plain table.

```bash
make loadable          # or use the existing build/dist/immu.dylib
node spike/lawliet/memory.mjs [workdir]   # default build/spike-lawliet
```

`run-output.txt` holds the output of the run the proposal quotes. No lawliet code
is used or copied. The toy embedding is a hashed bag of words, as lawliet's own
`rag_demo.py` uses.
