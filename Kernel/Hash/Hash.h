#pragma once

/*
	Central Hash Module - stable string ids and content hashes on the
	vendored xxhash

	Rules
	================================================================================
	- Pure functions: no initialization, no allocation, no state, safe from
					every thread and inside crash handlers.
	- Stable: the seeds are fixed at build time, so the same input hashes to
					the same value across runs, machines and builds. Suitable for
					settings keys, asset names, shader keys and cache keys that must
					survive a restart.
	- Not cryptographic: a hash is not a checksum for adversarial input and no
					collision handling exists here (the Containers map owns that).
	- Failures never crash: NULL / empty input hashes to 0.

	Notes
	================================================================================
	- The functions wrap the vendored XXH32 / XXH64 (see ThirdParty\Xxhash);
					Xxhash keeps its stability across versions for the classic hashes.
	- Hash_String32 / Hash_String64 hash the characters of a NUL-terminated
					string (the terminator is not part of the hash).
	- Hash_Data64 hashes raw bytes for content hashing; the seeded variant
					supports multi-part keys (for example two ids of an asset version).
	- Hash_Combine64 mixes two 64-bit values into one (order dependent: A,B and
					B,A hash differently), the building block of composite cache keys.

	Build
	================================================================================
	- Part of the Kernel project (Kernel\Hash\Hash.c), built as the static
					Kernel.lib.
*/


#include "../Utils/Types.h"

/* Stable 32-bit hash of the NUL-terminated string (0 for a NULL string). */
U32 Hash_String32(STR Text);

/* Stable 64-bit hash of the NUL-terminated string (0 for a NULL string). */
U64 Hash_String64(STR Text);

/* Stable 64-bit content hash of the bytes (0 for NULL data). */
U64 Hash_Data64(const void* Data, ISize Size);

/* The seeded variant, for multi-part keys (0 for NULL data). */
U64 Hash_Data64Seeded(const void* Data, ISize Size, U64 Seed);

/* Order dependent mix of the two values into one (0 for equal all-zero
* input; treat 0 as invalid when it carries meaning). */
U64 Hash_Combine64(U64 A, U64 B);
