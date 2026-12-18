/* image_trust.h - how far a package image is trusted: the one scale
 * wasmos_app_trust answers on and capability_manifest_grant_check decides on
 * (docs/architecture/10-capability-and-policy.md, "Signed Packages"). */
#ifndef WASMOS_IMAGE_TRUST_H
#define WASMOS_IMAGE_TRUST_H

/* APP_TRUST_*: the same scale as a peer sees it (abi/constants.yaml, app_trust),
 * as PROC_IPC_APP_VERIFY reports it. */
#include "../../../abi/generated/c/wasmos_constants.h"

/* No signature: bytecode only, ipc.basic only. */
#define WASMOS_APP_TRUST_UNSIGNED 0u
/* Signed with the build's system key: AOT code, every capability its manifest
 * declares (a kind that acts on requests also needs the requester). */
#define WASMOS_APP_TRUST_SYSTEM 1u
/* Signed with another trusted key (the build's app key, or one the keyring
 * registered): AOT code, ipc.basic and the app kinds (capability_kind_for_apps:
 * dma.buffer); never a critical kind. */
#define WASMOS_APP_TRUST_PUBLISHER 2u
/* Signed, but verified by no trusted key: refused -- unless the package's
 * digest is allowed, which makes it ALLOWED. */
#define WASMOS_APP_TRUST_INVALID 3u
/* INVALID, but the SHA-512 digest of the whole package is on the kernel's
 * allowlist ("start anyway"): admitted, and no more trusted than UNSIGNED --
 * bytecode only, ipc.basic only. */
#define WASMOS_APP_TRUST_ALLOWED 4u

_Static_assert(WASMOS_APP_TRUST_UNSIGNED == APP_TRUST_UNSIGNED, "abi/constants.yaml app_trust");
_Static_assert(WASMOS_APP_TRUST_SYSTEM == APP_TRUST_SYSTEM, "abi/constants.yaml app_trust");
_Static_assert(WASMOS_APP_TRUST_PUBLISHER == APP_TRUST_PUBLISHER, "abi/constants.yaml app_trust");
_Static_assert(WASMOS_APP_TRUST_INVALID == APP_TRUST_INVALID, "abi/constants.yaml app_trust");
_Static_assert(WASMOS_APP_TRUST_ALLOWED == APP_TRUST_ALLOWED, "abi/constants.yaml app_trust");

#endif /* WASMOS_IMAGE_TRUST_H */
