/* image_trust.h - how far a package image is trusted: the one scale
 * wasmos_app_trust answers on and capability_manifest_grant_check decides on
 * (docs/architecture/10-capability-and-policy.md, "Signed Packages"). */
#ifndef WASMOS_IMAGE_TRUST_H
#define WASMOS_IMAGE_TRUST_H

/* No signature: bytecode only, ipc.basic only. */
#define WASMOS_APP_TRUST_UNSIGNED 0u
/* Signed with the build's system key: AOT code, every capability its manifest
 * declares (a kind that acts on requests also needs the requester). */
#define WASMOS_APP_TRUST_SYSTEM 1u
/* Signed with another trusted key (the build's app key, or one the keyring
 * registered): AOT code, ipc.basic and the app kinds (capability_kind_for_apps:
 * dma.buffer); never a critical kind. */
#define WASMOS_APP_TRUST_PUBLISHER 2u
/* Signed, but verified by no trusted key: refused. */
#define WASMOS_APP_TRUST_INVALID 3u

#endif /* WASMOS_IMAGE_TRUST_H */
