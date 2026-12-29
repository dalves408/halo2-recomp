/*
 * kernel_crypto.c - Xbox Crypto Functions
 *
 * Implements SHA-1, RC4, HMAC-SHA1, and public key operations.
 *
 * The Xbox uses these for:
 *   - Save game signing (SHA-1 + HMAC)
 *   - Xbox Live authentication (RSA, RC4)
 *   - Content verification (SHA-1)
 *
 * Implementation uses Windows BCrypt API (available since Vista).
 * For save game compatibility, all crypto must produce identical outputs
 * to the original Xbox implementations.
 *
 * Note: RC4 is implemented manually since BCrypt deprecated it in newer
 * Windows versions. The Xbox RC4 is standard RC4 (ARC4).
 */

#include "kernel.h"
#include <string.h>
#include <stdint.h>

/* RECOMP_XC_TRACE=1: one line per kernel crypto call -- what was called and
 * with what lengths, never the data or keys. */
#include <stdio.h>
#include <stdlib.h>
static int xc_trace_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RECOMP_XC_TRACE"); on = e && e[0] == '1'; }
    return on;
}
#define XC_TRACE(...) do { if (xc_trace_on()) { fprintf(stderr, "  [XC] " __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* SHA-1 / RC4 / HMAC below are portable software implementations, so the
 * only platform dependency is BCrypt's types in the (unused) SHA_INTERNAL
 * struct. Keep it Windows-only. */
#if defined(_WIN32)
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif

/* ============================================================================
 * SHA-1
 *
 * Xbox SHA-1 is standard FIPS 180-1 SHA-1. We use BCrypt for correctness.
 * The XBOX_SHA_CONTEXT is our own structure (defined in kernel.h).
 * We store the BCrypt hash handle inside it.
 * ============================================================================ */

/* We use a wrapper since XBOX_SHA_CONTEXT may not be large enough for
 * BCrypt's internal state. Store BCrypt handles in a separate mapping. */

#if defined(_WIN32)
typedef struct _SHA_INTERNAL {
    BCRYPT_ALG_HANDLE  hAlg;
    BCRYPT_HASH_HANDLE hHash;
    UCHAR              hashObject[256]; /* BCrypt hash object buffer */
} SHA_INTERNAL;
#endif

/*
 * Since XBOX_SHA_CONTEXT is only 92 bytes (State[5] + Count[2] + Buffer[64]),
 * we can't fit a BCrypt handle in it. We use a simple software SHA-1 instead.
 * This also ensures byte-exact compatibility with the Xbox implementation.
 */

/* Software SHA-1 implementation - matches Xbox/FIPS exactly */

static ULONG sha1_rotate_left(ULONG value, int bits)
{
    return (value << bits) | (value >> (32 - bits));
}

static void sha1_transform(ULONG state[5], const UCHAR buffer[64])
{
    ULONG a, b, c, d, e, f, k, temp;
    ULONG w[80];
    int i;

    /* Prepare message schedule */
    for (i = 0; i < 16; i++) {
        w[i] = ((ULONG)buffer[i * 4] << 24)
             | ((ULONG)buffer[i * 4 + 1] << 16)
             | ((ULONG)buffer[i * 4 + 2] << 8)
             | ((ULONG)buffer[i * 4 + 3]);
    }
    for (i = 16; i < 80; i++) {
        w[i] = sha1_rotate_left(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    }

    a = state[0];
    b = state[1];
    c = state[2];
    d = state[3];
    e = state[4];

    for (i = 0; i < 80; i++) {
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDC;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6;
        }

        temp = sha1_rotate_left(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = sha1_rotate_left(b, 30);
        b = a;
        a = temp;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

VOID __stdcall xbox_XcSHAInit(PXBOX_SHA_CONTEXT ShaContext)
{
    XC_TRACE("SHAInit");
    if (!ShaContext)
        return;

    ShaContext->State[0] = 0x67452301;
    ShaContext->State[1] = 0xEFCDAB89;
    ShaContext->State[2] = 0x98BADCFE;
    ShaContext->State[3] = 0x10325476;
    ShaContext->State[4] = 0xC3D2E1F0;
    ShaContext->Count[0] = 0;
    ShaContext->Count[1] = 0;
    memset(ShaContext->Buffer, 0, 64);
}

VOID __stdcall xbox_XcSHAUpdate(PXBOX_SHA_CONTEXT ShaContext, const UCHAR* Input, ULONG InputLength)
{
    ULONG i, index, part_len;

    if (!ShaContext || !Input || InputLength == 0)
        return;

    index = (ShaContext->Count[0] >> 3) & 0x3F;

    /* Update bit count */
    ShaContext->Count[0] += (InputLength << 3);
    if (ShaContext->Count[0] < (InputLength << 3))
        ShaContext->Count[1]++;
    ShaContext->Count[1] += (InputLength >> 29);

    part_len = 64 - index;

    if (InputLength >= part_len) {
        memcpy(&ShaContext->Buffer[index], Input, part_len);
        sha1_transform(ShaContext->State, ShaContext->Buffer);

        for (i = part_len; i + 63 < InputLength; i += 64) {
            sha1_transform(ShaContext->State, &Input[i]);
        }

        index = 0;
    } else {
        i = 0;
    }

    memcpy(&ShaContext->Buffer[index], &Input[i], InputLength - i);
}

VOID __stdcall xbox_XcSHAFinal(PXBOX_SHA_CONTEXT ShaContext, UCHAR* Digest)
{
    UCHAR finalcount[8];
    UCHAR pad;
    ULONG i;

    if (!ShaContext || !Digest)
        return;

    /* Store bit count (big-endian) */
    for (i = 0; i < 4; i++) {
        finalcount[i]     = (UCHAR)((ShaContext->Count[1] >> ((3 - i) * 8)) & 0xFF);
        finalcount[i + 4] = (UCHAR)((ShaContext->Count[0] >> ((3 - i) * 8)) & 0xFF);
    }

    /* Pad to 56 mod 64 */
    pad = 0x80;
    xbox_XcSHAUpdate(ShaContext, &pad, 1);
    pad = 0x00;
    while ((ShaContext->Count[0] >> 3) % 64 != 56) {
        xbox_XcSHAUpdate(ShaContext, &pad, 1);
    }

    /* Append length */
    xbox_XcSHAUpdate(ShaContext, finalcount, 8);

    /* Output digest (big-endian) */
    for (i = 0; i < 5; i++) {
        Digest[i * 4]     = (UCHAR)((ShaContext->State[i] >> 24) & 0xFF);
        Digest[i * 4 + 1] = (UCHAR)((ShaContext->State[i] >> 16) & 0xFF);
        Digest[i * 4 + 2] = (UCHAR)((ShaContext->State[i] >> 8) & 0xFF);
        Digest[i * 4 + 3] = (UCHAR)((ShaContext->State[i]) & 0xFF);
    }
}

/* ============================================================================
 * RC4 (ARC4)
 *
 * Standard RC4 stream cipher. Used for Xbox Live encryption and some
 * save game protection. Implemented in software for portability.
 * ============================================================================ */

VOID __stdcall xbox_XcRC4Key(PXBOX_RC4_CONTEXT Rc4Context, ULONG KeyLength, const UCHAR* Key)
{
    XC_TRACE("RC4Key len %lu", (unsigned long)KeyLength);
    UCHAR temp;
    ULONG i;
    UCHAR j = 0;

    if (!Rc4Context || !Key || KeyLength == 0)
        return;

    /* KSA (Key-Scheduling Algorithm) */
    for (i = 0; i < 256; i++)
        Rc4Context->S[i] = (UCHAR)i;

    for (i = 0; i < 256; i++) {
        j = j + Rc4Context->S[i] + Key[i % KeyLength];
        temp = Rc4Context->S[i];
        Rc4Context->S[i] = Rc4Context->S[j];
        Rc4Context->S[j] = temp;
    }

    Rc4Context->i = 0;
    Rc4Context->j = 0;
}

VOID __stdcall xbox_XcRC4Crypt(PXBOX_RC4_CONTEXT Rc4Context, ULONG Length, UCHAR* Data)
{
    UCHAR temp;
    ULONG n;

    if (!Rc4Context || !Data || Length == 0)
        return;

    /* PRGA (Pseudo-Random Generation Algorithm) */
    for (n = 0; n < Length; n++) {
        Rc4Context->i++;
        Rc4Context->j += Rc4Context->S[Rc4Context->i];

        temp = Rc4Context->S[Rc4Context->i];
        Rc4Context->S[Rc4Context->i] = Rc4Context->S[Rc4Context->j];
        Rc4Context->S[Rc4Context->j] = temp;

        Data[n] ^= Rc4Context->S[(UCHAR)(Rc4Context->S[Rc4Context->i] + Rc4Context->S[Rc4Context->j])];
    }
}

/* ============================================================================
 * HMAC-SHA1
 *
 * Standard RFC 2104 HMAC using SHA-1. Used for save game authentication.
 * Xbox XcHMAC takes two data buffers to hash (Data1 and Data2, concatenated).
 * ============================================================================ */

VOID __stdcall xbox_XcHMAC(
    const UCHAR* Key, ULONG KeyLength,
    const UCHAR* Data1, ULONG Data1Length,
    const UCHAR* Data2, ULONG Data2Length,
    UCHAR* Digest)
{
    XC_TRACE("HMAC key %lu data %lu+%lu", (unsigned long)KeyLength, (unsigned long)Data1Length, (unsigned long)Data2Length);
    XBOX_SHA_CONTEXT sha;
    UCHAR key_block[64];
    UCHAR ipad[64];
    UCHAR opad[64];
    UCHAR inner_digest[20];
    ULONG i;

    if (!Key || !Digest)
        return;

    /* If key is longer than block size, hash it first */
    memset(key_block, 0, 64);
    if (KeyLength > 64) {
        xbox_XcSHAInit(&sha);
        xbox_XcSHAUpdate(&sha, Key, KeyLength);
        xbox_XcSHAFinal(&sha, key_block);
    } else {
        memcpy(key_block, Key, KeyLength);
    }

    /* Inner padding */
    for (i = 0; i < 64; i++)
        ipad[i] = key_block[i] ^ 0x36;

    /* Outer padding */
    for (i = 0; i < 64; i++)
        opad[i] = key_block[i] ^ 0x5C;

    /* Inner hash: SHA1(ipad || data1 || data2) */
    xbox_XcSHAInit(&sha);
    xbox_XcSHAUpdate(&sha, ipad, 64);
    if (Data1 && Data1Length > 0)
        xbox_XcSHAUpdate(&sha, Data1, Data1Length);
    if (Data2 && Data2Length > 0)
        xbox_XcSHAUpdate(&sha, Data2, Data2Length);
    xbox_XcSHAFinal(&sha, inner_digest);

    /* Outer hash: SHA1(opad || inner_digest) */
    xbox_XcSHAInit(&sha);
    xbox_XcSHAUpdate(&sha, opad, 64);
    xbox_XcSHAUpdate(&sha, inner_digest, 20);
    xbox_XcSHAFinal(&sha, Digest);

    /* A signed record usually keeps its signature beside the data: say whether
     * this digest matches the 12 bytes before Data1 or the 8 after it (neither
     * is printed). That is how a key that does not verify shows up. */
    if (xc_trace_on() && Data1 && Data1Length >= 16) {
        int before = memcmp(Digest, Data1 - 12, 12) == 0;
        int after = memcmp(Digest, Data1 + Data1Length, 8) == 0;
        if (before || after)
            XC_TRACE("HMAC result matches the signature %s the data", before ? "before" : "after");
    }

    /* Clean up sensitive data */
    SecureZeroMemory(key_block, sizeof(key_block));
    SecureZeroMemory(ipad, sizeof(ipad));
    SecureZeroMemory(opad, sizeof(opad));
    SecureZeroMemory(inner_digest, sizeof(inner_digest));
}

/* ============================================================================
 * Public Key Operations
 *
 * Used for Xbox Live authentication and content signing verification.
 * These are not needed for PC operation (no Xbox Live), so they're
 * stubbed to return failure/zero.
 * ============================================================================ */

ULONG __stdcall xbox_XcPKGetKeyLen(PVOID PublicKey)
{
    XC_TRACE("PKGetKeyLen (stub: 0)");
    (void)PublicKey;
    return 0;
}

ULONG __stdcall xbox_XcPKDecPrivate(PVOID PrivateKey, PVOID Input, PVOID Output)
{
    XC_TRACE("PKDecPrivate (stub: fails)");
    (void)PrivateKey;
    (void)Input;
    (void)Output;
    xbox_log(XBOX_LOG_WARN, XBOX_LOG_CRYPTO, "XcPKDecPrivate: stubbed (no Xbox Live)");
    return 0; /* Failure */
}

ULONG __stdcall xbox_XcPKEncPublic(PVOID PublicKey, PVOID Input, PVOID Output)
{
    XC_TRACE("PKEncPublic (stub: fails)");
    (void)PublicKey;
    (void)Input;
    (void)Output;
    xbox_log(XBOX_LOG_WARN, XBOX_LOG_CRYPTO, "XcPKEncPublic: stubbed (no Xbox Live)");
    return 0;
}

BOOLEAN __stdcall xbox_XcVerifyPKCS1Signature(PVOID Hash, PVOID PublicKey, PVOID Signature)
{
    XC_TRACE("VerifyPKCS1Signature (stub: TRUE)");
    (void)Hash;
    (void)PublicKey;
    (void)Signature;
    /* Return TRUE to bypass signature checks */
    return TRUE;
}

/* XcModExp(A, B, C, D, n): A = B^C mod D, each n little-endian DWORDs.
 *
 * XNet's key exchange is Diffie-Hellman over this (system link included):
 * each console sends g^x mod p and keys the session with (g^y)^x mod p. With
 * this stubbed the two ends never agreed on a key, and a system link join
 * found the host and then reported "This game session is no longer
 * available". Square-and-multiply with a shift-and-add modular multiply:
 * slow next to Montgomery, but a 768-bit exchange is a few milliseconds and
 * happens once per connection. */
#define MODEXP_MAX 64           /* DWORDs: 2048-bit */

static int bn_cmp(const uint32_t *a, const uint32_t *b, ULONG n)
{
    ULONG i = n;
    while (i--) {
        if (a[i] != b[i])
            return a[i] > b[i] ? 1 : -1;
    }
    return 0;
}

static void bn_sub(uint32_t *a, const uint32_t *b, ULONG n)     /* a -= b */
{
    uint64_t borrow = 0;
    ULONG i;
    for (i = 0; i < n; i++) {
        uint64_t d = (uint64_t)a[i] - b[i] - borrow;
        a[i] = (uint32_t)d;
        borrow = (d >> 63) & 1u;
    }
}

/* r = 2r + bit, then reduced: r < m on entry, so one subtraction suffices
 * (with the carry out of the top word standing for the bit above it). */
static void bn_dbl_mod(uint32_t *r, const uint32_t *m, ULONG n)
{
    uint32_t carry = 0;
    ULONG i;
    for (i = 0; i < n; i++) {
        uint32_t c = r[i] >> 31;
        r[i] = (r[i] << 1) | carry;
        carry = c;
    }
    if (carry || bn_cmp(r, m, n) >= 0)
        bn_sub(r, m, n);
}

static void bn_add_mod(uint32_t *r, const uint32_t *b, const uint32_t *m, ULONG n)
{
    uint64_t carry = 0;
    ULONG i;
    for (i = 0; i < n; i++) {
        uint64_t s = (uint64_t)r[i] + b[i] + carry;
        r[i] = (uint32_t)s;
        carry = s >> 32;
    }
    if (carry || bn_cmp(r, m, n) >= 0)
        bn_sub(r, m, n);
}

/* out = a * b mod m; a, b < m. */
static void bn_mulmod(uint32_t *out, const uint32_t *a, const uint32_t *b, const uint32_t *m, ULONG n)
{
    uint32_t r[MODEXP_MAX];
    int bit;
    memset(r, 0, n * 4u);
    for (bit = (int)(n * 32u) - 1; bit >= 0; bit--) {
        bn_dbl_mod(r, m, n);
        if ((a[bit >> 5] >> (bit & 31)) & 1u)
            bn_add_mod(r, b, m, n);
    }
    memcpy(out, r, n * 4u);
}

ULONG __stdcall xbox_XcModExp(PULONG Result, PULONG Base, PULONG Exponent, PULONG Modulus, ULONG ModulusLength)
{
    XC_TRACE("ModExp %lu dwords", (unsigned long)ModulusLength);
    uint32_t m[MODEXP_MAX], b[MODEXP_MAX], r[MODEXP_MAX], one[MODEXP_MAX];
    ULONG n = ModulusLength, top;
    int bit;

    if (!Result || !Base || !Exponent || !Modulus || n == 0 || n > MODEXP_MAX)
        return 0;
    memcpy(m, Modulus, n * 4u);
    for (top = n; top && m[top - 1] == 0; top--)
        ;
    if (!top)
        return 0;
    /* b = Base mod m (Base * 1), r = 1 mod m */
    memset(one, 0, sizeof one); one[0] = 1;
    {
        uint32_t base[MODEXP_MAX];
        memcpy(base, Base, n * 4u);
        memset(r, 0, n * 4u);
        for (bit = (int)(n * 32u) - 1; bit >= 0; bit--) {      /* r = base mod m, bit by bit */
            bn_dbl_mod(r, m, n);
            if ((base[bit >> 5] >> (bit & 31)) & 1u)
                bn_add_mod(r, one, m, n);
        }
        memcpy(b, r, n * 4u);
    }
    memset(r, 0, n * 4u);
    bn_add_mod(r, one, m, n);                                   /* r = 1 mod m */
    for (bit = (int)(n * 32u) - 1; bit >= 0; bit--) {
        bn_mulmod(r, r, r, m, n);
        if ((Exponent[bit >> 5] >> (bit & 31)) & 1u)
            bn_mulmod(r, r, b, m, n);
    }
    memcpy(Result, r, n * 4u);
    return 1;
}

/* ============================================================================
 * DES / 3DES
 *
 * XNet encrypts secured traffic (system link and Xbox Live) with DES or
 * triple DES in CBC mode through these. The key table is the title's opaque
 * buffer (XC_SERVICE_DES_TABLESIZE 0x80, DES3 0x180); here it holds a tag,
 * the cipher and the raw key, and the work is done by BCrypt in ECB mode
 * with the chaining done here (key handles cached by key), or by the
 * software cipher below where there is no BCrypt or it has no ECB mode.
 * Operation: 1 encrypts, 0 decrypts. Cipher: 0 DES, 1 triple DES.
 * ============================================================================ */

VOID __stdcall xbox_XcDESKeyParity(PUCHAR Key, ULONG KeyLength)
{
    ULONG i;
    if (!Key)
        return;
    for (i = 0; i < KeyLength; i++) {
        UCHAR v = (UCHAR)(Key[i] & 0xFE), c = v;
        c ^= c >> 4; c ^= c >> 2; c ^= c >> 1;
        Key[i] = (UCHAR)(v | ((c & 1u) ? 0u : 1u));             /* odd parity */
    }
}

#define DES_TAG 0x53454458u     /* "XDES" */

typedef struct { uint32_t tag, cipher; UCHAR key[24]; } DesTable;

VOID __stdcall xbox_XcKeyTable(ULONG CipherSelect, PVOID KeyTable, const UCHAR* Key)
{
    XC_TRACE("KeyTable cipher %lu", (unsigned long)CipherSelect);
    DesTable *t = (DesTable *)KeyTable;
    if (!t || !Key)
        return;
    t->tag = DES_TAG;
    t->cipher = CipherSelect ? 1u : 0u;
    memset(t->key, 0, sizeof t->key);
    memcpy(t->key, Key, CipherSelect ? 24u : 8u);
}

/* Software DES / triple DES (FIPS 46-3): the POSIX builds' only one, and the Windows builds' where BCrypt has no ECB
 * mode for DES. XNet's System Link traffic is DES/3DES-CBC under the title's LAN key, and a pass-through here left the
 * Linux dedicated server unable to read or answer any search (2026-12-08). Wine's BCrypt (Proton) ignores
 * ChainingModeECB for DES, and its CBC then divided by zero in libnettle at the first System Link packet, which closed
 * the game (2026-12-28). Triple DES is EDE with keys K1, K2, K3 (24 bytes), as BCrypt's 3DES. */
#if defined(_MSC_VER)
#define DES_TLS __declspec(thread)
#else
#define DES_TLS __thread
#endif
static const uint8_t des_ip[64] = { 58,50,42,34,26,18,10,2,60,52,44,36,28,20,12,4,62,54,46,38,30,22,14,6,64,56,48,40,32,24,16,8,
                                    57,49,41,33,25,17,9,1,59,51,43,35,27,19,11,3,61,53,45,37,29,21,13,5,63,55,47,39,31,23,15,7 };
static const uint8_t des_fp[64] = { 40,8,48,16,56,24,64,32,39,7,47,15,55,23,63,31,38,6,46,14,54,22,62,30,37,5,45,13,53,21,61,29,
                                    36,4,44,12,52,20,60,28,35,3,43,11,51,19,59,27,34,2,42,10,50,18,58,26,33,1,41,9,49,17,57,25 };
static const uint8_t des_e[48] = { 32,1,2,3,4,5,4,5,6,7,8,9,8,9,10,11,12,13,12,13,14,15,16,17,
                                   16,17,18,19,20,21,20,21,22,23,24,25,24,25,26,27,28,29,28,29,30,31,32,1 };
static const uint8_t des_p[32] = { 16,7,20,21,29,12,28,17,1,15,23,26,5,18,31,10,2,8,24,14,32,27,3,9,19,13,30,6,22,11,4,25 };
static const uint8_t des_pc1[56] = { 57,49,41,33,25,17,9,1,58,50,42,34,26,18,10,2,59,51,43,35,27,19,11,3,60,52,44,36,
                                     63,55,47,39,31,23,15,7,62,54,46,38,30,22,14,6,61,53,45,37,29,21,13,5,28,20,12,4 };
static const uint8_t des_pc2[48] = { 14,17,11,24,1,5,3,28,15,6,21,10,23,19,12,4,26,8,16,7,27,20,13,2,
                                     41,52,31,37,47,55,30,40,51,45,33,48,44,49,39,56,34,53,46,42,50,36,29,32 };
static const uint8_t des_rot[16] = { 1,1,2,2,2,2,2,2,1,2,2,2,2,2,2,1 };
static const uint8_t des_s[8][64] = {
 {14,4,13,1,2,15,11,8,3,10,6,12,5,9,0,7,0,15,7,4,14,2,13,1,10,6,12,11,9,5,3,8,4,1,14,8,13,6,2,11,15,12,9,7,3,10,5,0,15,12,8,2,4,9,1,7,5,11,3,14,10,0,6,13},
 {15,1,8,14,6,11,3,4,9,7,2,13,12,0,5,10,3,13,4,7,15,2,8,14,12,0,1,10,6,9,11,5,0,14,7,11,10,4,13,1,5,8,12,6,9,3,2,15,13,8,10,1,3,15,4,2,11,6,7,12,0,5,14,9},
 {10,0,9,14,6,3,15,5,1,13,12,7,11,4,2,8,13,7,0,9,3,4,6,10,2,8,5,14,12,11,15,1,13,6,4,9,8,15,3,0,11,1,2,12,5,10,14,7,1,10,13,0,6,9,8,7,4,15,14,3,11,5,2,12},
 {7,13,14,3,0,6,9,10,1,2,8,5,11,12,4,15,13,8,11,5,6,15,0,3,4,7,2,12,1,10,14,9,10,6,9,0,12,11,7,13,15,1,3,14,5,2,8,4,3,15,0,6,10,1,13,8,9,4,5,11,12,7,2,14},
 {2,12,4,1,7,10,11,6,8,5,3,15,13,0,14,9,14,11,2,12,4,7,13,1,5,0,15,10,3,9,8,6,4,2,1,11,10,13,7,8,15,9,12,5,6,3,0,14,11,8,12,7,1,14,2,13,6,15,0,9,10,4,5,3},
 {12,1,10,15,9,2,6,8,0,13,3,4,14,7,5,11,10,15,4,2,7,12,9,5,6,1,13,14,0,11,3,8,9,14,15,5,2,8,12,3,7,0,4,10,1,13,11,6,4,3,2,12,9,5,15,10,11,14,1,7,6,0,8,13},
 {4,11,2,14,15,0,8,13,3,12,9,7,5,10,6,1,13,0,11,7,4,9,1,10,14,3,5,12,2,15,8,6,1,4,11,13,12,3,7,14,10,15,6,8,0,5,9,2,6,11,13,8,1,4,10,7,9,5,0,15,14,2,3,12},
 {13,2,8,4,6,15,11,1,10,9,3,14,5,0,12,7,1,15,13,8,10,3,7,4,12,5,6,11,0,14,9,2,7,11,4,1,9,12,14,2,0,6,10,13,15,3,5,8,2,1,14,7,4,10,8,13,15,12,9,0,3,5,6,11} };

/* bit n (1 = most significant) of a value of `width` bits */
static uint64_t des_perm(uint64_t in, int in_width, const uint8_t *tab, int n)
{
    uint64_t out = 0;
    for (int i = 0; i < n; i++) out = (out << 1) | ((in >> (in_width - tab[i])) & 1u);
    return out;
}
static void des_subkeys(const UCHAR key[8], uint64_t sk[16])
{
    uint64_t k = 0, cd;
    uint32_t c, d;
    for (int i = 0; i < 8; i++) k = (k << 8) | key[i];
    cd = des_perm(k, 64, des_pc1, 56);
    c = (uint32_t)(cd >> 28) & 0xFFFFFFFu; d = (uint32_t)cd & 0xFFFFFFFu;
    for (int r = 0; r < 16; r++) {
        for (int s = 0; s < des_rot[r]; s++) { c = ((c << 1) | (c >> 27)) & 0xFFFFFFFu; d = ((d << 1) | (d >> 27)) & 0xFFFFFFFu; }
        sk[r] = des_perm(((uint64_t)c << 28) | d, 56, des_pc2, 48);
    }
}
static uint64_t des_one(uint64_t blk, const uint64_t sk[16], int encrypt)
{
    uint64_t x = des_perm(blk, 64, des_ip, 64);
    uint32_t l = (uint32_t)(x >> 32), r = (uint32_t)x;
    for (int i = 0; i < 16; i++) {
        uint64_t e = des_perm(r, 32, des_e, 48) ^ sk[encrypt ? i : 15 - i];
        uint32_t s = 0, t;
        for (int j = 0; j < 8; j++) {
            unsigned six = (unsigned)(e >> (42 - 6 * j)) & 0x3Fu;
            unsigned row = ((six & 0x20u) >> 4) | (six & 1u), col = (six >> 1) & 0xFu;
            s = (s << 4) | des_s[j][row * 16 + col];
        }
        t = l ^ (uint32_t)des_perm(s, 32, des_p, 32);
        l = r; r = t;
    }
    return des_perm(((uint64_t)r << 32) | l, 64, des_fp, 64);
}
static void des_block_soft(const DesTable *t, UCHAR *out, const UCHAR *in, int encrypt)
{
    static DES_TLS uint64_t sk[3][16];
    static DES_TLS UCHAR last_key[24];
    static DES_TLS int last_valid = -1;
    uint64_t b = 0;
    int i;
    if (!t || t->tag != DES_TAG) { memmove(out, in, 8); return; }
    if (last_valid != (int)t->cipher || memcmp(last_key, t->key, sizeof last_key)) {
        for (i = 0; i < (t->cipher ? 3 : 1); i++) des_subkeys(t->key + 8 * i, sk[i]);
        memcpy(last_key, t->key, sizeof last_key);
        last_valid = (int)t->cipher;
    }
    for (i = 0; i < 8; i++) b = (b << 8) | in[i];
    if (!t->cipher) b = des_one(b, sk[0], encrypt);
    else if (encrypt) b = des_one(des_one(des_one(b, sk[0], 1), sk[1], 0), sk[2], 1);
    else b = des_one(des_one(des_one(b, sk[2], 0), sk[1], 1), sk[0], 0);
    for (i = 7; i >= 0; i--) { out[i] = (UCHAR)b; b >>= 8; }
}

#if defined(_WIN32)
typedef struct { uint32_t cipher; UCHAR key[24]; BCRYPT_KEY_HANDLE h; } DesKeyEnt;

static BCRYPT_KEY_HANDLE des_key(const DesTable *t)
{
    static BCRYPT_ALG_HANDLE alg[2];
    static volatile LONG no_ecb[2];     /* this BCrypt has no ECB mode for the cipher: des_block_soft does it */
    static DesKeyEnt cache[16];
    static unsigned next;
    static SRWLOCK lock = SRWLOCK_INIT;
    BCRYPT_KEY_HANDLE h = NULL;
    unsigned i;

    if (no_ecb[t->cipher])
        return NULL;
    AcquireSRWLockExclusive(&lock);
    for (i = 0; i < 16; i++)
        if (cache[i].h && cache[i].cipher == t->cipher && !memcmp(cache[i].key, t->key, sizeof t->key)) {
            h = cache[i].h;
            goto out;
        }
    if (!alg[t->cipher]) {
        if (BCryptOpenAlgorithmProvider(&alg[t->cipher], t->cipher ? BCRYPT_3DES_ALGORITHM : BCRYPT_DES_ALGORITHM, NULL, 0) != 0)
            goto out;
        /* Wine's BCrypt refuses ECB for DES and stays in CBC, which with no vector divides by zero (libnettle) */
        if (BCryptSetProperty(alg[t->cipher], BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB,
                              sizeof(BCRYPT_CHAIN_MODE_ECB), 0) != 0) {
            BCryptCloseAlgorithmProvider(alg[t->cipher], 0);
            alg[t->cipher] = NULL;
            no_ecb[t->cipher] = 1;
            goto out;
        }
    }
    if (BCryptGenerateSymmetricKey(alg[t->cipher], &h, NULL, 0, (PUCHAR)t->key, t->cipher ? 24u : 8u, 0) != 0) {
        h = NULL;
        goto out;
    }
    i = next++ % 16u;
    if (cache[i].h)
        BCryptDestroyKey(cache[i].h);
    cache[i].cipher = t->cipher;
    memcpy(cache[i].key, t->key, sizeof t->key);
    cache[i].h = h;
out:
    ReleaseSRWLockExclusive(&lock);
    return h;
}

static void des_block(const DesTable *t, UCHAR *out, const UCHAR *in, int encrypt)
{
    BCRYPT_KEY_HANDLE h = (t && t->tag == DES_TAG) ? des_key(t) : NULL;
    UCHAR buf[8];
    ULONG got = 0;
    if (!h) { des_block_soft(t, out, in, encrypt); return; }    /* a table that is not one is copied there */
    memcpy(buf, in, 8);
    if (encrypt)
        BCryptEncrypt(h, buf, 8, NULL, NULL, 0, out, 8, &got, 0);
    else
        BCryptDecrypt(h, buf, 8, NULL, NULL, 0, out, 8, &got, 0);
}
#else
static void des_block(const DesTable *t, UCHAR *out, const UCHAR *in, int encrypt)
{
    des_block_soft(t, out, in, encrypt);
}
#endif

VOID __stdcall xbox_XcBlockCrypt(ULONG CipherSelect, PVOID Output, PVOID Input, PVOID KeyTable, ULONG Operation)
{
    (void)CipherSelect;
    if (!Output || !Input)
        return;
    des_block((const DesTable *)KeyTable, (UCHAR *)Output, (const UCHAR *)Input, Operation != 0);
}

VOID __stdcall xbox_XcBlockCryptCBC(
    ULONG CipherSelect, ULONG OutputLength, PVOID Output, PVOID Input,
    PVOID KeyTable, ULONG Operation, PVOID FeedbackVector)
{
    XC_TRACE("BlockCryptCBC cipher %lu len %lu op %lu", (unsigned long)CipherSelect, (unsigned long)OutputLength, (unsigned long)Operation);
    UCHAR *out = (UCHAR *)Output, *fb = (UCHAR *)FeedbackVector;
    const UCHAR *in = (const UCHAR *)Input;
    const DesTable *t = (const DesTable *)KeyTable;
    ULONG off, k;
    (void)CipherSelect;
    if (!out || !in || !fb)
        return;
    for (off = 0; off + 8 <= OutputLength; off += 8) {
        UCHAR blk[8], save[8];
        if (Operation) {
            for (k = 0; k < 8; k++) blk[k] = (UCHAR)(in[off + k] ^ fb[k]);
            des_block(t, out + off, blk, 1);
            memcpy(fb, out + off, 8);
        } else {
            memcpy(save, in + off, 8);
            des_block(t, blk, save, 0);
            for (k = 0; k < 8; k++) out[off + k] = (UCHAR)(blk[k] ^ fb[k]);
            memcpy(fb, save, 8);
        }
    }
}

VOID __stdcall xbox_XcCryptService(ULONG Operation, PVOID Param)
{
    XC_TRACE("CryptService op %lu (stub)", (unsigned long)Operation);
    (void)Operation;
    (void)Param;
}

VOID __stdcall xbox_XcUpdateCrypto(PVOID Param1, PVOID Param2)
{
    (void)Param1;
    (void)Param2;
}
