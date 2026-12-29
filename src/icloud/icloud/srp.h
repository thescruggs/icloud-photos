// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QString>

#include <memory>

namespace icloud
{

/// Hash function used throughout an SRP exchange.
enum class SrpHash {
    Sha1,
    Sha256,
};

/// A safe-prime group (N, g) as big-endian byte strings.
struct SrpGroup {
    QByteArray N;
    QByteArray g;

    /// RFC 5054 Appendix A, 1024-bit group (used by the Appendix B test vectors).
    static SrpGroup rfc5054_1024();
    /// RFC 5054 Appendix A, 2048-bit group (used by Apple's idmsa sign-in).
    static SrpGroup rfc5054_2048();
};

/**
 * Client side of SRP-6a as specified by RFC 5054 (padded k and u), with the
 * proof messages computed the way the Python `srp` package does in its
 * `rfc5054_enable()` mode, which is what Apple's idmsa endpoint expects:
 *
 *   x  = H(s | H(I | ":" | P))          (I is empty when usernameInX is false)
 *   k  = H(PAD(N) | PAD(g))
 *   u  = H(PAD(A) | PAD(B))
 *   S  = (B - k*g^x) ^ (a + u*x) mod N
 *   K  = H(S)                           (S without padding)
 *   M1 = H((H(N) xor H(PAD(g))) | H(I) | s | A | B | K)   (A, B without padding)
 *   M2 = H(A | M1 | K)
 *
 * The private value a is wiped on destruction. Only non-deprecated OpenSSL
 * BIGNUM and EVP APIs are used.
 */
class Srp6aClient
{
public:
    Srp6aClient(SrpGroup group, SrpHash hash, bool usernameInX);
    ~Srp6aClient();
    Srp6aClient(const Srp6aClient &) = delete;
    Srp6aClient &operator=(const Srp6aClient &) = delete;

    /// Use a fixed private value instead of a random one (test vectors only).
    void setPrivateValueForTesting(const QByteArray &a);

    /// Client public value A = g^a mod N, minimal big-endian encoding.
    /// Generates a random 256-bit private value on first use.
    QByteArray publicValue();

    /**
     * Process the server's salt and public value B. Returns false (with
     * errorString() set) if B is invalid (B mod N == 0) or u == 0.
     * \a password is the raw secret fed into x (for Apple: the PBKDF2 output).
     */
    bool processChallenge(const QByteArray &username, const QByteArray &password, const QByteArray &salt, const QByteArray &serverPublic);

    /// M1, valid after a successful processChallenge().
    QByteArray clientProof() const;
    /// The M2 the server is expected to send (Apple asks the client to send it instead).
    QByteArray expectedServerProof() const;
    /// K = H(S).
    QByteArray sessionKey() const;
    /// Constant-time comparison of a server-sent M2 against the expected one.
    bool verifyServerProof(const QByteArray &serverProof) const;

    QString errorString() const;

    // Intermediate values, exposed so the class can be checked against vectors.
    QByteArray multiplier() const; ///< k
    QByteArray scramble() const; ///< u (after processChallenge)
    QByteArray premasterSecret() const; ///< S, padded to |N| (after processChallenge)
    QByteArray privateKeyX() const; ///< x (after processChallenge)

    /// x as defined above.
    static QByteArray computeX(SrpHash hash, const QByteArray &salt, const QByteArray &username, const QByteArray &password, bool usernameInX);
    /// v = g^x mod N, padded to |N|.
    static QByteArray computeVerifier(const SrpGroup &group, const QByteArray &x);

    static QByteArray digest(SrpHash hash, const QByteArray &data);

private:
    struct Private;
    std::unique_ptr<Private> d;
};

/// Apple's password pre-processing for the `s2k` and `s2k_fo` SRP protocols.
namespace ApplePassword
{
/// SHA-256 of the UTF-8 password: raw digest for "s2k", lowercase hex digest
/// (as ASCII) for "s2k_fo". Returns an empty array for any other protocol.
QByteArray preHash(const QByteArray &passwordUtf8, const QString &protocol);
/// PBKDF2-HMAC-SHA256(preHash, salt, iterations, 32 bytes).
/// Returns an empty array on failure.
QByteArray deriveKey(const QByteArray &preHash, const QByteArray &salt, int iterations, int keyLength = 32);
/// Overwrite a buffer holding secret material with zeros and clear it.
void wipe(QByteArray &secret);
} // namespace ApplePassword

} // namespace icloud
