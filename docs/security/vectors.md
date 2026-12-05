# Security v1 deterministic vectors

These are synthetic inputs for the application key schedule, not a TLS
handshake or live session. Hex is in byte order, with no whitespace required
in binary decoding. `root` and `aux` stand in for verified TLS exporter output;
production MUST obtain them from TLS. The vectors are generated using Python
HMAC/SHA-384 and the cryptography AESGCM implementation, and will be consumed
by the C tests as the security module is implemented.

## Binding

- `sid`: `a0a1a2a3a4a5a6a7a8a9aaabacadaeaf`
- `root`: `000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f`
- `control exporter context`: `0100a0a1a2a3a4a5a6a7a8a9aaabacadaeaf`
- `aux exporter context (video, instance 7)`: `0100a0a1a2a3a4a5a6a7a8a9aaabacadaeaf040700000000000000`
- `aux`: `303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f`
- `Kbind`: `8f19c318cef5fb9c779590e96e814cf8ef2745e3db6b96d1ff7e3f3575d53afe648e190d864099e6dd3459f15647d4eb`
- `proof`: `d106ed0ac52c15b577e1fe58dcbc1f4bf9b8791aec69995c8ca0275de13bd626c6a39aa88785ee57a45ff8508a0ef01b`
- `BIND_REQUEST full frame`: `574453430100040049000000a0a1a2a3a4a5a6a7a8a9aaabacadaeaf040700000000000000d106ed0ac52c15b577e1fe58dcbc1f4bf9b8791aec69995c8ca0275de13bd626c6a39aa88785ee57a45ff8508a0ef01b`

## Main challenge

Domain 1, direction 1, epoch 0, packet number 0.

- `info`: `0100a0a1a2a3a4a5a6a7a8a9aaabacadaeaf010100000000`
- `key`: `8c94909dc7cd3453caf9a061dbef0d21531d8ebebbe7708470bb2e564be3c12e`
- `iv`: `3c90cd660390ea7223c13e00`
- `nonce`: `3c90cd660390ea7223c13e00`
- `AAD`: `57440104000000000000000000000000`
- `plaintext`: `000102030405060708090a0b0c0d0e0f`
- `ciphertext`: `189754032fc823dc8106b72a66d75a19`
- `tag`: `4abb2625e1c188bf2093af6840abf008`
- `complete datagram`: `57440104000000000000000000000000189754032fc823dc8106b72a66d75a194abb2625e1c188bf2093af6840abf008`

## Main response

Domain 1, direction 2, epoch 0, packet number 0.

- `info`: `0100a0a1a2a3a4a5a6a7a8a9aaabacadaeaf010200000000`
- `key`: `2b8b450e56510d06ef2c73630e44a6334902e821af43eb0a29a38fb7de1e8dcf`
- `iv`: `2ef90fbee16b66c77e497b4a`
- `nonce`: `2ef90fbee16b66c77e497b4a`
- `AAD`: `57440105000000000000000000000000`
- `plaintext`: `000102030405060708090a0b0c0d0e0f`
- `ciphertext`: `ab6f1ce00f4712db858eede2c8dfe918`
- `tag`: `a4ff7548a8943a5a1d86eefdc9ca75d4`
- `complete datagram`: `57440105000000000000000000000000ab6f1ce00f4712db858eede2c8dfe918a4ff7548a8943a5a1d86eefdc9ca75d4`

## MTU challenge

Domain 2, direction 1, epoch 0, packet number 0.

- `info`: `0100a0a1a2a3a4a5a6a7a8a9aaabacadaeaf020100000000`
- `key`: `3f67072849ee04a5442ca5ab23d6ce021e695af1efaaf219983aaa4ebce47ac8`
- `iv`: `5eccae0c4c3e3d0a0a1e9327`
- `nonce`: `5eccae0c4c3e3d0a0a1e9327`
- `AAD`: `57440106000000000000000000000000`
- `plaintext`: `000102030405060708090a0b0c0d0e0f`
- `ciphertext`: `544de859c4f29892a3413c81d08dba15`
- `tag`: `b93cecd553470977d16de9c9a386d635`
- `complete datagram`: `57440106000000000000000000000000544de859c4f29892a3413c81d08dba15b93cecd553470977d16de9c9a386d635`

## Rekeyed main challenge

Domain 1, direction 1, epoch 1, packet number 0.

- `info`: `0100a0a1a2a3a4a5a6a7a8a9aaabacadaeaf010101000000`
- `key`: `a15db546ef45968aeaff609e0169961215fb8f20e319b791e4cddf9c5b49f0a5`
- `iv`: `0fba4d164cea331495943113`
- `nonce`: `0fba4d164cea331495943113`
- `AAD`: `57440104010000000000000000000000`
- `plaintext`: `000102030405060708090a0b0c0d0e0f`
- `ciphertext`: `1d5386efd284c56bc15276dc50167d58`
- `tag`: `5aa107aa10df22d496eadbfa45651cec`
- `complete datagram`: `574401040100000000000000000000001d5386efd284c56bc15276dc50167d585aa107aa10df22d496eadbfa45651cec`

## Nonzero sequence

Domain 1, direction 1, epoch 1, packet number 72623859790382856.

- `info`: `0100a0a1a2a3a4a5a6a7a8a9aaabacadaeaf010101000000`
- `key`: `a15db546ef45968aeaff609e0169961215fb8f20e319b791e4cddf9c5b49f0a5`
- `iv`: `0fba4d164cea331495943113`
- `nonce`: `0fba4d1644ed351191973312`
- `AAD`: `57440104010000000807060504030201`
- `plaintext`: `000102030405060708090a0b0c0d0e0f`
- `ciphertext`: `54577d95127b8abe2921989743c7569e`
- `tag`: `81f0e3d39541c8114ed6637d0a7400ee`
- `complete datagram`: `5744010401000000080706050403020154577d95127b8abe2921989743c7569e81f0e3d39541c8114ed6637d0a7400ee`

The nonzero sequence example tests encoding only; that packet number is beyond
the configured production per-key invocation ceiling and is not admissible as
a normal first packet. Production sequence values also obey usage budgets.
Negative vectors: flip any bit of AAD, ciphertext or tag; open MUST fail (or
be rejected before crypto if the header becomes invalid). The replay test must
reject the same valid datagram on its second delivery without resetting state.
