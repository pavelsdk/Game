/*
        Hash.c - the stable string ids and content hashes (see Hash.h).
*/

#include "Hash.h"

#include <string.h>

#define XXH_INLINE_ALL
#include "../ThirdParty/Xxhash/xxhash.h"

// Fixed build time seeds (stable ids across runs, machines and builds).
#define HASH_SEED32 0x50485350u // "PHSP"
#define HASH_SEED64 0x5048535050485350ull

U32 Hash_String32(STR Text)
{
        if (Text == NULL)
        {
                return 0;
        }
        return XXH32(Text, (size_t)strlen(Text), HASH_SEED32);
}

U64 Hash_String64(STR Text)
{
        if (Text == NULL)
        {
                return 0;
        }
        return XXH64(Text, (size_t)strlen(Text), HASH_SEED64);
}

U64 Hash_Data64(const void* Data, ISize Size)
{
        if (Data == NULL || Size <= 0)
        {
                return 0;
        }
        return XXH64(Data, (size_t)Size, HASH_SEED64);
}

U64 Hash_Data64Seeded(const void* Data, ISize Size, U64 Seed)
{
        if (Data == NULL || Size <= 0)
        {
                return 0;
        }
        return XXH64(Data, (size_t)Size, Seed);
}

U64 Hash_Combine64(U64 A, U64 B)
{
        U64 Pair[2];

        Pair[0] = A;
        Pair[1] = B;
        return XXH64(Pair, sizeof(Pair), HASH_SEED64);
}
