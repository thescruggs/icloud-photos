// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/srp.h>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/params.h>

#include <memory>

namespace icloud
{

namespace
{

struct BnDeleter {
    void operator()(BIGNUM *bn) const
    {
        BN_clear_free(bn);
    }
};
struct BnCtxDeleter {
    void operator()(BN_CTX *ctx) const
    {
        BN_CTX_free(ctx);
    }
};
using Bn = std::unique_ptr<BIGNUM, BnDeleter>;
using BnCtx = std::unique_ptr<BN_CTX, BnCtxDeleter>;

Bn newBn()
{
    return Bn(BN_new());
}

Bn fromBytes(const QByteArray &bytes)
{
    return Bn(BN_bin2bn(reinterpret_cast<const unsigned char *>(bytes.constData()), int(bytes.size()), nullptr));
}

QByteArray toBytes(const BIGNUM *bn)
{
    QByteArray out(BN_num_bytes(bn), Qt::Uninitialized);
    if (!out.isEmpty()) {
        BN_bn2bin(bn, reinterpret_cast<unsigned char *>(out.data()));
    }
    return out;
}

QByteArray toPadded(const BIGNUM *bn, int length)
{
    QByteArray out(length, Qt::Uninitialized);
    if (BN_bn2binpad(bn, reinterpret_cast<unsigned char *>(out.data()), length) != length) {
        return {};
    }
    return out;
}

const char *mdName(SrpHash hash)
{
    return hash == SrpHash::Sha1 ? "SHA1" : "SHA256";
}

// RFC 5054 Appendix A.
const char kN1024[] =
    "EEAF0AB9ADB38DD69C33F80AFA8FC5E86072618775FF3C0B9EA2314C9C256576"
    "D674DF7496EA81D3383B4813D692C6E0E0D5D8E250B98BE48E495C1D6089DAD1"
    "5DC7D7B46154D6B6CE8EF4AD69B15D4982559B297BCF1885C529F566660E57EC"
    "68EDBC3C05726CC02FD4CBF4976EAA9AFD5138FE8376435B9FC61D2FC0EB06E3";

const char kN2048[] =
    "AC6BDB41324A9A9BF166DE5E1389582FAF72B6651987EE07FC3192943DB56050"
    "A37329CBB4A099ED8193E0757767A13DD52312AB4B03310DCD7F48A9DA04FD50"
    "E8083969EDB767B0CF6095179A163AB3661A05FBD5FAAAE82918A9962F0B93B8"
    "55F97993EC975EEAA80D740ADBF4FF747359D041D5C33EA71D281E446B14773B"
    "CA97B43A23FB801676BD207A436C6481F1D2B9078717461A5B9D32E688F87748"
    "544523B524B0D57D5EA77A2775D2ECFA032CFBDBF52FB3786160279004E57AE6"
    "AF874E7303CE53299CCC041C7BC308D82A5698F3A8D0C38271AE35F8E9DBFBB6"
    "94B5C803D89F7AE435DE236D525F54759B65E372FCD68EF20FA7111F9E4AFF73";

} // namespace

SrpGroup SrpGroup::rfc5054_1024()
{
    return {QByteArray::fromHex(kN1024), QByteArray(1, '\x02')};
}

SrpGroup SrpGroup::rfc5054_2048()
{
    return {QByteArray::fromHex(kN2048), QByteArray(1, '\x02')};
}

QByteArray Srp6aClient::digest(SrpHash hash, const QByteArray &data)
{
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int outLen = 0;
    EVP_MD *md = EVP_MD_fetch(nullptr, mdName(hash), nullptr);
    if (!md) {
        return {};
    }
    const int ok = EVP_Digest(data.constData(), size_t(data.size()), out, &outLen, md, nullptr);
    EVP_MD_free(md);
    if (ok != 1) {
        return {};
    }
    return QByteArray(reinterpret_cast<const char *>(out), int(outLen));
}

struct Srp6aClient::Private {
    SrpGroup group;
    SrpHash hash;
    bool usernameInX;
    Bn N;
    Bn g;
    int nLength = 0;
    BnCtx ctx{BN_CTX_new()};
    Bn a;
    Bn A;
    QByteArray k;
    QByteArray u;
    QByteArray S;
    QByteArray x;
    QByteArray K;
    QByteArray M1;
    QByteArray M2;
    QString error;

    QByteArray H(const QByteArray &data) const
    {
        return Srp6aClient::digest(hash, data);
    }
};

Srp6aClient::Srp6aClient(SrpGroup group, SrpHash hash, bool usernameInX)
    : d(std::make_unique<Private>())
{
    d->group = std::move(group);
    d->hash = hash;
    d->usernameInX = usernameInX;
    d->N = fromBytes(d->group.N);
    d->g = fromBytes(d->group.g);
    d->nLength = BN_num_bytes(d->N.get());
    d->k = d->H(toPadded(d->N.get(), d->nLength) + toPadded(d->g.get(), d->nLength));
}

Srp6aClient::~Srp6aClient()
{
    ApplePassword::wipe(d->x);
    ApplePassword::wipe(d->S);
    ApplePassword::wipe(d->K);
}

void Srp6aClient::setPrivateValueForTesting(const QByteArray &a)
{
    d->a = fromBytes(a);
    d->A.reset();
}

QByteArray Srp6aClient::publicValue()
{
    if (!d->a) {
        d->a = newBn();
        // 256 bits, as the Python srp package uses; a >= 1 is guaranteed by top=0.
        if (BN_priv_rand_ex(d->a.get(), 256, BN_RAND_TOP_ONE, BN_RAND_BOTTOM_ANY, 0, d->ctx.get()) != 1) {
            d->error = QStringLiteral("random number generation failed");
            return {};
        }
    }
    BN_set_flags(d->a.get(), BN_FLG_CONSTTIME);
    if (!d->A) {
        d->A = newBn();
        BN_mod_exp(d->A.get(), d->g.get(), d->a.get(), d->N.get(), d->ctx.get());
    }
    return toBytes(d->A.get());
}

QByteArray Srp6aClient::computeX(SrpHash hash, const QByteArray &salt, const QByteArray &username, const QByteArray &password, bool usernameInX)
{
    const QByteArray inner = digest(hash, (usernameInX ? username : QByteArray()) + ':' + password);
    return digest(hash, salt + inner);
}

QByteArray Srp6aClient::computeVerifier(const SrpGroup &group, const QByteArray &x)
{
    Bn N = fromBytes(group.N);
    Bn g = fromBytes(group.g);
    Bn bx = fromBytes(x);
    Bn v = newBn();
    BnCtx ctx(BN_CTX_new());
    BN_mod_exp(v.get(), g.get(), bx.get(), N.get(), ctx.get());
    return toPadded(v.get(), BN_num_bytes(N.get()));
}

bool Srp6aClient::processChallenge(const QByteArray &username, const QByteArray &password, const QByteArray &salt, const QByteArray &serverPublic)
{
    d->M1.clear();
    d->M2.clear();
    if (publicValue().isEmpty()) {
        return false;
    }
    BN_CTX *ctx = d->ctx.get();
    const BIGNUM *N = d->N.get();

    Bn B = fromBytes(serverPublic);
    Bn tmp = newBn();
    BN_nnmod(tmp.get(), B.get(), N, ctx);
    if (serverPublic.isEmpty() || BN_is_zero(tmp.get())) {
        d->error = QStringLiteral("invalid server public value");
        return false;
    }

    d->u = d->H(toPadded(d->A.get(), d->nLength) + toPadded(B.get(), d->nLength));
    Bn u = fromBytes(d->u);
    if (BN_is_zero(u.get())) {
        d->error = QStringLiteral("invalid scrambling parameter");
        return false;
    }

    d->x = computeX(d->hash, salt, username, password, d->usernameInX);
    Bn x = fromBytes(d->x);
    BN_set_flags(x.get(), BN_FLG_CONSTTIME);
    Bn k = fromBytes(d->k);

    // S = (B - k * g^x) ^ (a + u * x) mod N
    Bn gx = newBn();
    Bn kgx = newBn();
    Bn base = newBn();
    Bn ux = newBn();
    Bn exponent = newBn();
    Bn S = newBn();
    BN_mod_exp(gx.get(), d->g.get(), x.get(), N, ctx);
    BN_mod_mul(kgx.get(), k.get(), gx.get(), N, ctx);
    BN_mod_sub(base.get(), B.get(), kgx.get(), N, ctx);
    BN_mul(ux.get(), u.get(), x.get(), ctx);
    BN_add(exponent.get(), d->a.get(), ux.get());
    BN_set_flags(exponent.get(), BN_FLG_CONSTTIME);
    BN_mod_exp(S.get(), base.get(), exponent.get(), N, ctx);

    d->S = toPadded(S.get(), d->nLength);
    d->K = d->H(toBytes(S.get()));

    const QByteArray hN = d->H(toBytes(N));
    const QByteArray hg = d->H(toPadded(d->g.get(), d->nLength));
    QByteArray hNxorg(hN.size(), Qt::Uninitialized);
    for (qsizetype i = 0; i < hN.size(); ++i) {
        hNxorg[i] = char(hN[i] ^ hg[i]);
    }
    const QByteArray A = toBytes(d->A.get());
    d->M1 = d->H(hNxorg + d->H(username) + salt + A + toBytes(B.get()) + d->K);
    d->M2 = d->H(A + d->M1 + d->K);
    return true;
}

QByteArray Srp6aClient::clientProof() const
{
    return d->M1;
}

QByteArray Srp6aClient::expectedServerProof() const
{
    return d->M2;
}

QByteArray Srp6aClient::sessionKey() const
{
    return d->K;
}

bool Srp6aClient::verifyServerProof(const QByteArray &serverProof) const
{
    if (d->M2.isEmpty() || serverProof.size() != d->M2.size()) {
        return false;
    }
    return CRYPTO_memcmp(serverProof.constData(), d->M2.constData(), size_t(d->M2.size())) == 0;
}

QString Srp6aClient::errorString() const
{
    return d->error;
}

QByteArray Srp6aClient::multiplier() const
{
    return d->k;
}

QByteArray Srp6aClient::scramble() const
{
    return d->u;
}

QByteArray Srp6aClient::premasterSecret() const
{
    return d->S;
}

QByteArray Srp6aClient::privateKeyX() const
{
    return d->x;
}

namespace ApplePassword
{

QByteArray preHash(const QByteArray &passwordUtf8, const QString &protocol)
{
    QByteArray digest = Srp6aClient::digest(SrpHash::Sha256, passwordUtf8);
    if (protocol == QLatin1String("s2k")) {
        return digest;
    }
    if (protocol == QLatin1String("s2k_fo")) {
        QByteArray hex = digest.toHex();
        wipe(digest);
        return hex;
    }
    wipe(digest);
    return {};
}

QByteArray deriveKey(const QByteArray &preHash, const QByteArray &salt, int iterations, int keyLength)
{
    if (iterations <= 0 || keyLength <= 0) {
        return {};
    }
    EVP_KDF *kdf = EVP_KDF_fetch(nullptr, "PBKDF2", nullptr);
    if (!kdf) {
        return {};
    }
    EVP_KDF_CTX *kctx = EVP_KDF_CTX_new(kdf);
    EVP_KDF_free(kdf);
    if (!kctx) {
        return {};
    }
    char digestName[] = "SHA256";
    unsigned int iter = unsigned(iterations);
    int pkcs5 = 1; // disable SP 800-132 lower-bound checks; Apple chooses the parameters
    // OSSL_PARAM wants non-const pointers; the KDF only reads them.
    QByteArray pass = preHash;
    QByteArray saltCopy = salt;
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_PASSWORD, pass.data(), size_t(pass.size())),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT, saltCopy.data(), size_t(saltCopy.size())),
        OSSL_PARAM_construct_uint(OSSL_KDF_PARAM_ITER, &iter),
        OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digestName, 0),
        OSSL_PARAM_construct_int(OSSL_KDF_PARAM_PKCS5, &pkcs5),
        OSSL_PARAM_construct_end(),
    };
    QByteArray out(keyLength, Qt::Uninitialized);
    const int ok = EVP_KDF_derive(kctx, reinterpret_cast<unsigned char *>(out.data()), size_t(out.size()), params);
    EVP_KDF_CTX_free(kctx);
    wipe(pass);
    if (ok != 1) {
        wipe(out);
        return {};
    }
    return out;
}

void wipe(QByteArray &secret)
{
    if (!secret.isEmpty()) {
        // data() detaches if shared; we can only wipe our own copy.
        OPENSSL_cleanse(secret.data(), size_t(secret.size()));
    }
    secret.clear();
}

} // namespace ApplePassword

} // namespace icloud
