// SPDX-License-Identifier: GPL-3.0-or-later
// A minimal SRP-6a server written independently of icloud::Srp6aClient (only the
// hash helper is shared), used to check the client and to play Apple in tests.
#pragma once

#include <icloud/srp.h>

#include <openssl/bn.h>
#include <openssl/rand.h>

#include <QByteArray>

class TestSrpServer
{
public:
    TestSrpServer(icloud::SrpGroup group, icloud::SrpHash hash, QByteArray x, QByteArray salt, QByteArray b = {})
        : m_group(std::move(group))
        , m_hash(hash)
        , m_salt(std::move(salt))
        , m_ctx(BN_CTX_new())
    {
        m_N = bn(m_group.N);
        m_g = bn(m_group.g);
        m_len = BN_num_bytes(m_N);
        if (b.isEmpty()) {
            b.resize(32);
            RAND_bytes(reinterpret_cast<unsigned char *>(b.data()), int(b.size()));
        }
        m_b = bn(b);
        BIGNUM *bx = bn(x);
        m_v = BN_new();
        BN_mod_exp(m_v, m_g, bx, m_N, m_ctx);
        BN_free(bx);
        BIGNUM *k = bn(H(pad(m_N) + pad(m_g)));
        BIGNUM *kv = BN_new();
        BIGNUM *gb = BN_new();
        m_B = BN_new();
        BN_mod_mul(kv, k, m_v, m_N, m_ctx);
        BN_mod_exp(gb, m_g, m_b, m_N, m_ctx);
        BN_mod_add(m_B, kv, gb, m_N, m_ctx);
        BN_free(k);
        BN_free(kv);
        BN_free(gb);
    }
    ~TestSrpServer()
    {
        for (BIGNUM *n : {m_N, m_g, m_b, m_v, m_B}) {
            BN_free(n);
        }
        BN_CTX_free(m_ctx);
    }
    TestSrpServer(const TestSrpServer &) = delete;
    TestSrpServer &operator=(const TestSrpServer &) = delete;

    QByteArray publicB() const
    {
        return bytes(m_B);
    }
    QByteArray verifierPadded() const
    {
        return pad(m_v);
    }

    /// Check the client's M1. On success fills the server's M2, K and S.
    bool verify(const QByteArray &username, const QByteArray &A, const QByteArray &m1)
    {
        BIGNUM *a = bn(A);
        BIGNUM *amod = BN_new();
        BN_nnmod(amod, a, m_N, m_ctx);
        const bool zero = BN_is_zero(amod);
        BN_free(amod);
        if (zero) {
            BN_free(a);
            return false;
        }
        BIGNUM *u = bn(H(pad(a) + pad(m_B)));
        BIGNUM *vu = BN_new();
        BIGNUM *avu = BN_new();
        BIGNUM *S = BN_new();
        BN_mod_exp(vu, m_v, u, m_N, m_ctx);
        BN_mod_mul(avu, a, vu, m_N, m_ctx);
        BN_mod_exp(S, avu, m_b, m_N, m_ctx);
        m_S = pad(S);
        m_K = H(bytes(S));
        const QByteArray hN = H(bytes(m_N));
        const QByteArray hg = H(pad(m_g));
        QByteArray x(hN.size(), '\0');
        for (int i = 0; i < hN.size(); ++i) {
            x[i] = char(hN[i] ^ hg[i]);
        }
        const QByteArray expected = H(x + H(username) + m_salt + bytes(a) + bytes(m_B) + m_K);
        m_M2 = H(bytes(a) + expected + m_K);
        BN_free(a);
        BN_free(u);
        BN_free(vu);
        BN_free(avu);
        BN_free(S);
        return expected == m1;
    }
    QByteArray serverProof() const
    {
        return m_M2;
    }
    QByteArray sessionKey() const
    {
        return m_K;
    }
    QByteArray premasterSecret() const
    {
        return m_S;
    }

private:
    static BIGNUM *bn(const QByteArray &b)
    {
        return BN_bin2bn(reinterpret_cast<const unsigned char *>(b.constData()), int(b.size()), nullptr);
    }
    static QByteArray bytes(const BIGNUM *n)
    {
        QByteArray out(BN_num_bytes(n), '\0');
        BN_bn2bin(n, reinterpret_cast<unsigned char *>(out.data()));
        return out;
    }
    QByteArray pad(const BIGNUM *n) const
    {
        QByteArray out(m_len, '\0');
        BN_bn2binpad(n, reinterpret_cast<unsigned char *>(out.data()), m_len);
        return out;
    }
    QByteArray H(const QByteArray &d) const
    {
        return icloud::Srp6aClient::digest(m_hash, d);
    }

    icloud::SrpGroup m_group;
    icloud::SrpHash m_hash;
    QByteArray m_salt;
    BN_CTX *m_ctx;
    BIGNUM *m_N = nullptr;
    BIGNUM *m_g = nullptr;
    BIGNUM *m_b = nullptr;
    BIGNUM *m_v = nullptr;
    BIGNUM *m_B = nullptr;
    int m_len = 0;
    QByteArray m_S;
    QByteArray m_K;
    QByteArray m_M2;
};
