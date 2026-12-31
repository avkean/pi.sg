# Mixed v2 models

Fixed tables for `codecs/mixed2/`. Their hashes are in `models/checksums.json`. Changing any of them breaks existing links.

- `ngram.bin`: byte sequences that occur in at least three public links.
- `slug.bin`: words, separators, and short byte sequences in paths.
- `hosts.bin`: domains from the Majestic Million list, and letter sequences in host names.
- `escapes.bin`: percent-encoded text.
- `match.bin`: weights for repeats inside one URL.
- `mix.bin`: weights that combine the predictions.

Sources and the license, CC BY-SA 4.0, are in `NOTICE.md`.
