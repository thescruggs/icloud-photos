// SPDX-License-Identifier: GPL-3.0-or-later
// nimbus-auth-cli: try the iCloud sign-in from a terminal.
//
// Makes at most one password attempt per run and never retries on its own.
// With --session-file PATH the session is saved (mode 0600) after a successful
// sign-in and restored on the next run, exercising the restore path.

#include <icloud/session.h>
#include <icloud/version.h>

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QTimer>

#include <csignal>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>

#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

using namespace icloud;
using namespace Qt::StringLiterals;

namespace
{

termios g_savedTerm{};
volatile std::sig_atomic_t g_echoOff = 0;

void restoreTerminal()
{
    if (g_echoOff) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_savedTerm);
        g_echoOff = 0;
    }
}

void onSignal(int sig)
{
    restoreTerminal();
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

void out(const QString &text)
{
    std::cout << text.toLocal8Bit().constData() << std::endl;
}

void err(const QString &text)
{
    std::cerr << text.toLocal8Bit().constData() << std::endl;
}

/// Read one line from the terminal. With \a secret, echo is disabled.
/// Returns false on EOF.
bool prompt(const char *label, std::string &line, bool secret = false)
{
    std::cout << label << std::flush;
    if (secret && isatty(STDIN_FILENO)) {
        termios t{};
        if (tcgetattr(STDIN_FILENO, &g_savedTerm) == 0) {
            t = g_savedTerm;
            t.c_lflag &= ~tcflag_t(ECHO);
            t.c_lflag |= ECHONL;
            g_echoOff = 1;
            tcsetattr(STDIN_FILENO, TCSANOW, &t);
        }
    }
    const bool ok = bool(std::getline(std::cin, line));
    restoreTerminal();
    if (secret && !isatty(STDIN_FILENO)) {
        std::cout << std::endl;
    }
    return ok;
}

void wipe(std::string &s)
{
    if (!s.empty()) {
        explicit_bzero(s.data(), s.size());
    }
    s.clear();
}

QString maskDsid(const QString &dsid)
{
    if (dsid.size() <= 2) {
        return u"**"_s;
    }
    return QString(dsid.size() - 2, u'*') + dsid.right(2);
}

class Cli : public QObject
{
public:
    Cli(QString sessionFile)
        : m_sessionFile(std::move(sessionFile))
    {
        connect(&m_session, &Session::signedIn, this, &Cli::onSignedIn);
        connect(&m_session, &Session::signInFailed, this, [this](const AuthError &e) {
            err(u"Sign-in failed: "_s + e.toString());
            if (e.kind == AuthError::Kind::BadCredentials) {
                err(u"Not retrying. Check the Apple ID and password, then run again."_s);
            } else if (e.kind == AuthError::Kind::AccountLocked) {
                err(u"Unlock the account at https://iforgot.apple.com before trying again."_s);
            }
            QCoreApplication::exit(2);
        });
        connect(&m_session, &Session::restoreFailed, this, &Cli::onRestoreFailed);
        connect(&m_session, &Session::twoFactorRequired, this, &Cli::onTwoFactor);
        connect(&m_session, &Session::twoFactorCodeRejected, this, [this](const AuthError &e) {
            err(u"Code not accepted: "_s + e.toString());
            QTimer::singleShot(0, this, &Cli::askForCode);
        });
        connect(&m_session, &Session::smsCodeSent, this, [this](int id) {
            out(u"A code was texted to phone %1."_s.arg(id));
            QTimer::singleShot(0, this, &Cli::askForCode);
        });
        connect(&m_session, &Session::smsCodeRequestFailed, this, [this](const AuthError &e) {
            err(u"Could not send a text message: "_s + e.toString());
            QTimer::singleShot(0, this, &Cli::askForCode);
        });
    }

    void start()
    {
        if (!m_sessionFile.isEmpty() && QFileInfo::exists(m_sessionFile)) {
            QFile f(m_sessionFile);
            if (!f.open(QIODevice::ReadOnly)) {
                err(u"Cannot read %1"_s.arg(m_sessionFile));
                QCoreApplication::exit(1);
                return;
            }
            const QFileDevice::Permissions perms = f.permissions();
            if (perms & (QFileDevice::ReadGroup | QFileDevice::ReadOther | QFileDevice::WriteGroup | QFileDevice::WriteOther)) {
                err(u"Warning: %1 is readable by other users; it holds your iCloud session. Run: chmod 600 %1"_s.arg(m_sessionFile));
            }
            const auto data = SessionData::fromJson(QJsonDocument::fromJson(f.readAll()).object());
            if (!data) {
                err(u"%1 is not a session file written by this tool. Remove it or pick another path."_s.arg(m_sessionFile));
                QCoreApplication::exit(1);
                return;
            }
            out(u"Restoring the saved session for %1..."_s.arg(data->accountName));
            m_session.restore(*data);
            return;
        }
        std::string appleId;
        if (!prompt("Apple ID: ", appleId) || appleId.empty()) {
            QCoreApplication::exit(1);
            return;
        }
        passwordSignIn(QString::fromStdString(appleId));
    }

private:
    void passwordSignIn(const QString &appleId)
    {
        if (m_passwordTried) {
            // Never a second password attempt in one run.
            QCoreApplication::exit(2);
            return;
        }
        std::string password;
        if (!prompt("Password (not shown): ", password, true) || password.empty()) {
            wipe(password);
            QCoreApplication::exit(1);
            return;
        }
        m_passwordTried = true;
        QString pw = QString::fromStdString(password);
        wipe(password);
        out(u"Signing in..."_s);
        m_session.signIn(appleId, pw);
        pw.fill(u'\0');
        pw.clear();
    }

    void onRestoreFailed(const AuthError &e)
    {
        err(u"Could not restore the saved session: "_s + e.toString());
        if (e.kind != AuthError::Kind::SessionExpired) {
            err(u"The session file was left unchanged. Run again later."_s);
            QCoreApplication::exit(1);
            return;
        }
        QString account = m_session.accountName();
        if (account.isEmpty()) {
            std::string appleId;
            if (!prompt("Apple ID: ", appleId) || appleId.empty()) {
                QCoreApplication::exit(1);
                return;
            }
            account = QString::fromStdString(appleId);
        } else {
            out(u"Signing in again as %1 (the saved trust token may skip two-factor)."_s.arg(account));
        }
        passwordSignIn(account);
    }

    void onTwoFactor()
    {
        if (m_session.codeDelivery() == Session::CodeDelivery::Sms) {
            out(u"Two-factor authentication: a code was texted to phone %1."_s.arg(m_session.smsPhoneNumberId()));
        } else {
            out(u"Two-factor authentication: a code should appear on your trusted Apple devices."_s);
        }
        const auto phones = m_session.trustedPhoneNumbers();
        if (!phones.isEmpty()) {
            out(u"Trusted phone numbers (type \"sms N\" to get a text instead):"_s);
            for (const auto &p : phones) {
                out(u"  %1: %2"_s.arg(p.id).arg(p.obfuscatedNumber));
            }
        }
        askForCode();
    }

    void askForCode()
    {
        if (m_session.state() != Session::State::AwaitingTwoFactor) {
            return;
        }
        if (++m_codePrompts > 5) {
            err(u"Too many attempts; giving up."_s);
            m_session.cancel();
            return;
        }
        std::string line;
        if (!prompt("Verification code (empty line to abort): ", line) || line.empty()) {
            m_session.cancel();
            return;
        }
        const QString input = QString::fromStdString(line).trimmed();
        wipe(line);
        if (input.startsWith(u"sms"_s, Qt::CaseInsensitive)) {
            bool ok = false;
            const int id = input.mid(3).trimmed().toInt(&ok);
            if (!ok) {
                err(u"Usage: sms N"_s);
                QTimer::singleShot(0, this, &Cli::askForCode);
                return;
            }
            m_session.requestSmsCode(id);
            return;
        }
        out(u"Checking the code..."_s);
        m_session.submitTwoFactorCode(input);
    }

    void onSignedIn()
    {
        out(u"Signed in as %1 (dsid %2)."_s.arg(m_session.accountName(), maskDsid(m_session.dsid())));
        const QUrl ck = m_session.webserviceUrl(u"ckdatabasews"_s);
        out(u"ckdatabasews: %1"_s.arg(ck.isValid() ? ck.toString() : u"(not offered for this account)"_s));
        if (!m_sessionFile.isEmpty()) {
            if (!save()) {
                QCoreApplication::exit(1);
                return;
            }
            out(u"Session saved to %1 (mode 0600)."_s.arg(m_sessionFile));
        }
        QCoreApplication::exit(0);
    }

    bool save()
    {
        QSaveFile f(m_sessionFile);
        if (!f.open(QIODevice::WriteOnly)) {
            err(u"Cannot write %1: %2"_s.arg(m_sessionFile, f.errorString()));
            return false;
        }
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        f.write(QJsonDocument(m_session.sessionData().toJson()).toJson());
        if (!f.commit()) {
            err(u"Cannot write %1: %2"_s.arg(m_sessionFile, f.errorString()));
            return false;
        }
        ::chmod(QFile::encodeName(m_sessionFile).constData(), S_IRUSR | S_IWUSR);
        return true;
    }

    Session m_session;
    QString m_sessionFile;
    bool m_passwordTried = false;
    int m_codePrompts = 0;
};

} // namespace

int main(int argc, char **argv)
{
    ::umask(077);
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(u"nimbus-auth-cli"_s);

    QCommandLineParser parser;
    parser.setApplicationDescription(u"Sign in to iCloud the way Nimbus Photos does, to test the sign-in against your own account."_s);
    parser.addHelpOption();
    const QCommandLineOption sessionFile(u"session-file"_s, u"Save the session to PATH after signing in, and restore it from there on the next run."_s, u"PATH"_s);
    const QCommandLineOption verbose(u"verbose"_s, u"Log each request (method, host and path only; never secrets)."_s);
    parser.addOption(sessionFile);
    parser.addOption(verbose);
    parser.process(app);

    if (parser.isSet(verbose)) {
        QLoggingCategory::setFilterRules(u"nimbus.icloud.*=true"_s);
    } else {
        QLoggingCategory::setFilterRules(u"nimbus.icloud.*.info=false"_s);
    }

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    out(u"nimbus-auth-cli (%1). One password attempt per run; nothing is retried automatically."_s.arg(Version::openSslVersion()));
    Cli cli(parser.value(sessionFile));
    QTimer::singleShot(0, &cli, [&cli]() {
        cli.start();
    });
    const int rc = app.exec();
    restoreTerminal();
    return rc;
}
