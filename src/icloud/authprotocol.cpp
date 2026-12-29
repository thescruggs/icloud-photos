// SPDX-License-Identifier: GPL-3.0-or-later
#include "authprotocol_p.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>

namespace icloud::authprotocol
{

using namespace Qt::StringLiterals;

namespace
{

QJsonObject jsonObject(const QByteArray &body)
{
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(body, &err);
    return err.error == QJsonParseError::NoError ? doc.object() : QJsonObject();
}

QString codeString(const QJsonValue &v)
{
    if (v.isString()) {
        return v.toString();
    }
    if (v.isDouble()) {
        return QString::number(qint64(v.toDouble()));
    }
    return {};
}

QList<QJsonObject> serviceErrors(const QJsonObject &body)
{
    QList<QJsonObject> out;
    for (const QString &key : {u"serviceErrors"_s, u"service_errors"_s}) {
        const QJsonArray array = body.value(key).toArray();
        for (const QJsonValue &v : array) {
            if (v.isObject()) {
                out.append(v.toObject());
            }
        }
    }
    return out;
}

AuthError withApple(AuthError::Kind kind, const HttpResponse &r, const QString &fallback)
{
    const AppleError apple = appleError(r.body);
    return AuthError::make(kind, apple.message.isEmpty() ? fallback : apple.message, r.status, apple.code);
}

bool truthy(const QJsonValue &v)
{
    if (v.isString()) {
        return !v.toString().isEmpty();
    }
    if (v.isArray()) {
        return !v.toArray().isEmpty();
    }
    if (v.isObject()) {
        return !v.toObject().isEmpty();
    }
    if (v.isBool()) {
        return v.toBool();
    }
    if (v.isDouble()) {
        return v.toDouble() != 0;
    }
    return false;
}

bool hasSecurityKey(const QJsonObject &o)
{
    const QJsonObject fsa = o.value(u"fsaChallenge"_s).toObject();
    if (truthy(fsa.value(u"challenge"_s)) && truthy(fsa.value(u"keyHandles"_s)) && truthy(fsa.value(u"rpId"_s))) {
        return true;
    }
    return !o.value(u"keyNames"_s).toArray().isEmpty();
}

std::optional<TrustedPhoneNumber> phoneFrom(const QJsonValue &v)
{
    const QJsonObject o = v.toObject();
    const QJsonValue idValue = o.value(u"id"_s);
    TrustedPhoneNumber p;
    if (idValue.isDouble()) {
        p.id = idValue.toInt();
    } else if (idValue.isString()) {
        bool ok = false;
        p.id = idValue.toString().toInt(&ok);
        if (!ok) {
            return std::nullopt;
        }
    } else {
        return std::nullopt;
    }
    p.obfuscatedNumber = o.value(u"obfuscatedNumber"_s).toString();
    if (p.obfuscatedNumber.isEmpty()) {
        p.obfuscatedNumber = o.value(u"numberWithDialCode"_s).toString();
    }
    p.pushMode = o.value(u"pushMode"_s).toString();
    const QJsonValue nonFteu = o.value(u"nonFTEU"_s);
    if (nonFteu.isBool()) {
        p.nonFteu = nonFteu.toBool() ? 1 : 0;
    }
    return p;
}

} // namespace

AppleError appleError(const QByteArray &body)
{
    const QJsonObject o = jsonObject(body);
    AppleError e;
    const auto errors = serviceErrors(o);
    if (!errors.isEmpty()) {
        e.code = codeString(errors.first().value(u"code"_s));
        e.message = errors.first().value(u"message"_s).toString();
        if (e.message.isEmpty()) {
            e.message = errors.first().value(u"title"_s).toString();
        }
        return e;
    }
    e.code = codeString(o.value(u"errorCode"_s));
    if (e.code.isEmpty()) {
        e.code = codeString(o.value(u"serverErrorCode"_s));
    }
    for (const QString &key : {u"errorMessage"_s, u"reason"_s, u"errorReason"_s, u"error"_s}) {
        if (o.value(key).isString() && !o.value(key).toString().isEmpty()) {
            e.message = o.value(key).toString();
            break;
        }
    }
    return e;
}

bool hasServiceError(const HttpResponse &response, const QString &code)
{
    const auto errors = serviceErrors(jsonObject(response.body));
    for (const QJsonObject &e : errors) {
        if (codeString(e.value(u"code"_s)) == code) {
            return true;
        }
    }
    return false;
}

AuthError mapIdmsaError(const HttpResponse &r, Step step)
{
    if (r.networkError) {
        return AuthError::make(AuthError::Kind::Network, r.errorString);
    }
    if (hasServiceError(r, u"-20209"_s)) {
        return withApple(AuthError::Kind::AccountLocked, r, u"this Apple ID is locked"_s);
    }
    if (hasServiceError(r, u"-900007"_s)) {
        return withApple(AuthError::Kind::RateLimited, r, u"Apple refused the request; try again later"_s);
    }
    if (r.status == 429 || r.status == 503) {
        return withApple(AuthError::Kind::RateLimited, r, u"Apple asked to slow down; try again later"_s);
    }
    if (r.status >= 500) {
        return withApple(AuthError::Kind::ServerError, r, u"Apple's sign-in service failed"_s);
    }
    if (r.status == 401 && (step == Step::SignInInit || step == Step::SignInComplete)) {
        return withApple(AuthError::Kind::BadCredentials, r, u"Apple ID or password incorrect"_s);
    }
    return withApple(AuthError::Kind::ProtocolChanged, r, u"unexpected answer from Apple's sign-in service (HTTP %1)"_s.arg(r.status));
}

AuthError mapSetupError(const HttpResponse &r)
{
    if (r.networkError) {
        return AuthError::make(AuthError::Kind::Network, r.errorString);
    }
    if (hasServiceError(r, u"-20209"_s)) {
        return withApple(AuthError::Kind::AccountLocked, r, u"this Apple ID is locked"_s);
    }
    const AppleError apple = appleError(r.body);
    if (apple.code == "ZONE_NOT_FOUND"_L1 || apple.code == "AUTHENTICATION_FAILED"_L1) {
        return AuthError::make(AuthError::Kind::Unsupported, u"finish setting up iCloud at icloud.com first"_s, r.status, apple.code);
    }
    if (apple.code == "ACCESS_DENIED"_L1 || r.status == 429 || r.status == 503) {
        return withApple(AuthError::Kind::RateLimited, r, u"Apple asked to slow down; try again later"_s);
    }
    if (r.status == 401 || r.status == 421 || r.status == 450) {
        return withApple(AuthError::Kind::SessionExpired, r, u"the iCloud session is no longer valid"_s);
    }
    if (r.status >= 500) {
        return withApple(AuthError::Kind::ServerError, r, u"iCloud service error"_s);
    }
    return withApple(AuthError::Kind::ProtocolChanged, r, u"unexpected answer from iCloud (HTTP %1)"_s.arg(r.status));
}

std::optional<InitChallenge> parseInitResponse(const QByteArray &body)
{
    const QJsonObject o = jsonObject(body);
    if (o.isEmpty()) {
        return std::nullopt;
    }
    const QJsonValue salt = o.value(u"salt"_s);
    const QJsonValue b = o.value(u"b"_s);
    const QJsonValue c = o.value(u"c"_s);
    const QJsonValue iteration = o.value(u"iteration"_s);
    const QJsonValue protocol = o.value(u"protocol"_s);
    if (!salt.isString() || !b.isString() || c.isUndefined() || c.isNull() || !iteration.isDouble() || !protocol.isString()) {
        return std::nullopt;
    }
    const double iter = iteration.toDouble();
    if (iter < 1 || iter > 10'000'000 || iter != double(qint64(iter))) {
        return std::nullopt;
    }
    const QString proto = protocol.toString();
    if (proto != "s2k"_L1 && proto != "s2k_fo"_L1) {
        return std::nullopt;
    }
    const auto saltBytes = QByteArray::fromBase64Encoding(salt.toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    const auto bBytes = QByteArray::fromBase64Encoding(b.toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    if (!saltBytes || !bBytes || saltBytes.decoded.isEmpty() || bBytes.decoded.isEmpty()) {
        return std::nullopt;
    }
    InitChallenge ch;
    ch.salt = saltBytes.decoded;
    ch.serverPublic = bBytes.decoded;
    ch.c = c;
    ch.iterations = int(iter);
    ch.protocol = proto;
    return ch;
}

TwoFactorOptions parseTwoFactorOptions(const QByteArray &body)
{
    TwoFactorOptions out;
    QJsonObject root;
    static const QRegularExpression scriptRe(u"<script\\b([^>]*)>(.*?)</script\\s*>"_s,
                                             QRegularExpression::DotMatchesEverythingOption | QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression classRe(u"class\\s*=\\s*[\"']([^\"']*)[\"']"_s, QRegularExpression::CaseInsensitiveOption);
    const QString text = QString::fromUtf8(body);
    auto it = scriptRe.globalMatch(text);
    while (it.hasNext()) {
        const auto m = it.next();
        const auto cls = classRe.match(m.captured(1));
        if (cls.hasMatch() && cls.captured(1).split(u' ', Qt::SkipEmptyParts).contains(u"boot_args"_s)) {
            root = jsonObject(m.captured(2).trimmed().toUtf8());
            break;
        }
    }
    if (root.isEmpty()) {
        root = jsonObject(body);
    }
    if (root.isEmpty()) {
        return out;
    }
    const QJsonObject direct = root.value(u"direct"_s).isObject() ? root.value(u"direct"_s).toObject() : root;
    const QJsonObject twoSV = direct.value(u"twoSV"_s).isObject() ? direct.value(u"twoSV"_s).toObject() : direct;
    const QJsonObject pnv = twoSV.value(u"phoneNumberVerification"_s).toObject();
    const QJsonObject bridgePnv = twoSV.value(u"bridgeInitiateData"_s).toObject().value(u"phoneNumberVerification"_s).toObject();
    const QJsonObject rootPnv = root.value(u"phoneNumberVerification"_s).toObject();

    QSet<int> seen;
    auto addList = [&](const QJsonValue &list) {
        const QJsonArray array = list.toArray();
        for (const QJsonValue &v : array) {
            if (const auto p = phoneFrom(v); p && !seen.contains(p->id)) {
                seen.insert(p->id);
                out.phones.append(*p);
            }
        }
    };
    auto addOne = [&](const QJsonValue &v) {
        if (const auto p = phoneFrom(v); p && !seen.contains(p->id)) {
            seen.insert(p->id);
            out.phones.append(*p);
        }
    };
    addOne(pnv.value(u"trustedPhoneNumber"_s));
    addList(pnv.value(u"trustedPhoneNumbers"_s));
    addOne(bridgePnv.value(u"trustedPhoneNumber"_s));
    addList(bridgePnv.value(u"trustedPhoneNumbers"_s));
    addOne(root.value(u"trustedPhoneNumber"_s));
    addList(root.value(u"trustedPhoneNumbers"_s));
    addOne(rootPnv.value(u"trustedPhoneNumber"_s));
    addList(rootPnv.value(u"trustedPhoneNumbers"_s));

    const QJsonValue hasDevices = direct.value(u"hasTrustedDevices"_s);
    if (hasDevices.isBool()) {
        out.hasTrustedDevices = hasDevices.toBool();
    }
    out.securityKey = hasSecurityKey(root) || hasSecurityKey(direct) || hasSecurityKey(twoSV);
    for (const QJsonObject &sc : {pnv.value(u"securityCode"_s).toObject(), root.value(u"securityCode"_s).toObject()}) {
        const int length = sc.value(u"length"_s).toInt();
        if (length >= 4 && length <= 10) {
            out.codeLength = length;
            break;
        }
    }
    return out;
}

CodeVerdict evaluateCodeResponse(const HttpResponse &r, bool sms)
{
    using K = AuthError::Kind;
    CodeVerdict v;
    if (r.networkError) {
        v.outcome = CodeVerdict::Rejected;
        v.error = AuthError::make(K::Network, r.errorString);
        return v;
    }
    const QJsonObject body = jsonObject(r.body);
    const QJsonObject sc = body.value(u"securityCode"_s).toObject();
    if (sc.value(u"securityCodeLocked"_s).toBool() || hasServiceError(r, u"-20209"_s)) {
        v.outcome = CodeVerdict::Fatal;
        v.error = withApple(K::AccountLocked, r, u"code entry is locked for this Apple ID"_s);
        return v;
    }
    if (sc.value(u"tooManyCodesValidated"_s).toBool()) {
        v.outcome = CodeVerdict::Fatal;
        v.error = withApple(K::RateLimited, r, u"too many codes were entered; try again later"_s);
        return v;
    }
    const QJsonValue valid = sc.value(u"valid"_s);
    if (r.status >= 200 && r.status < 300) {
        if (valid.isBool() && !valid.toBool()) {
            v.outcome = CodeVerdict::Rejected;
            v.error = withApple(K::TwoFactorCodeWrong, r, u"incorrect verification code"_s);
        } else {
            v.outcome = CodeVerdict::Accepted;
        }
        return v;
    }
    // Apple can accept a code and still answer 409 (pyicloud, icloudpd), or 412
    // with a repair session for SMS (pyicloud).
    if (r.status == 409 && valid.isBool() && valid.toBool()) {
        v.outcome = CodeVerdict::Accepted;
        return v;
    }
    if (sms && r.status == 412 && !r.header("X-Apple-Repair-Session-Token").isEmpty()) {
        v.outcome = CodeVerdict::Accepted;
        return v;
    }
    if (r.status == 400 || r.status == 401 || r.status == 409 || hasServiceError(r, u"-21669"_s)) {
        v.outcome = CodeVerdict::Rejected;
        v.error = withApple(K::TwoFactorCodeWrong, r, u"incorrect verification code"_s);
        return v;
    }
    if (r.status == 429 || r.status == 503) {
        v.outcome = CodeVerdict::Rejected;
        v.error = withApple(K::RateLimited, r, u"Apple asked to slow down; wait before entering another code"_s);
        return v;
    }
    if (r.status >= 500) {
        v.outcome = CodeVerdict::Rejected;
        v.error = withApple(K::ServerError, r, u"Apple could not check the code"_s);
        return v;
    }
    v.outcome = CodeVerdict::Fatal;
    v.error = withApple(K::ProtocolChanged, r, u"unexpected answer to the verification code (HTTP %1)"_s.arg(r.status));
    return v;
}

} // namespace icloud::authprotocol
