## Summary

<!-- Briefly describe what this PR changes and why. -->

## Verification

Explicitly mark each affected surface as **`verified`** (with exact commands and hardware used) or **`unrun`**:

- **Offline / macOS arm64:** `verified` / `unrun` (commands: ...)
- **Live AMD GPU hardware:** `verified` / `unrun` (GPU model, commands: ...)

## Checklist

- [ ] Commit messages and PR title follow Conventional Commits (`<type>(<scope>): <summary>`).
- [ ] All targets compile cleanly with `-Wall -Wextra -Werror`.
- [ ] `make test-asan` passes cleanly.
- [ ] `bash tests/test_sdk_consumer.sh`, `bash tests/test_macrdna_install.sh`, and `bash tests/test_recipes_offline.sh` pass (when touching SDK, packaging, install scripts, or recipes).
- [ ] `third_party/mac_linuxgpu` remains unmodified.
- [ ] Documentation updated where behavior, flags, or contracts changed.
