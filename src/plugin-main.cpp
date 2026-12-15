#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

#include <obs-module.h>
#include <obs-frontend-api.h>
#include "SettingsDialog.hpp"

#include <QMainWindow>
#include <QAction>
#include <QFile>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QUrl>
#include <QUrlQuery>
#include <QTcpServer>
#include <QTcpSocket>
#include <QDesktopServices>
#include <QRegularExpression>
#include <QTimer>
#include <QList>
#include <QMetaObject>

#include <thread>
#include <atomic>
#include <functional>
#include <algorithm>
#include <cmath>
#include <string>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-spotify-sr", "pl-PL")

// ==========================================
// NATYWNY KLIENT HTTPS (WINDOWS WINHTTP)
// ==========================================
struct HttpHeader {
    QString name;
    QString value;
};

static void winHttpAsyncRequest(
    QObject *context,
    const QString &method,
    const QString &urlStr,
    const QList<HttpHeader> &headers,
    const QByteArray &body,
    std::function<void(int statusCode, const QByteArray &responseBody, const QString &error)> callback)
{
    std::thread([context, method, urlStr, headers, body, callback]() {
        std::wstring wUrl = urlStr.toStdWString();
        URL_COMPONENTS urlComp{};
        urlComp.dwStructSize = sizeof(urlComp);
        wchar_t hostName[256]{};
        wchar_t urlPath[4096]{};
        urlComp.lpszHostName = hostName;
        urlComp.dwHostNameLength = 256;
        urlComp.lpszUrlPath = urlPath;
        urlComp.dwUrlPathLength = 4096;

        if (!WinHttpCrackUrl(wUrl.c_str(), static_cast<DWORD>(wUrl.length()), 0, &urlComp)) {
            QMetaObject::invokeMethod(context, [callback]() {
                callback(0, QByteArray(), "Nieprawidłowy adres URL");
            }, Qt::QueuedConnection);
            return;
        }

        HINTERNET hSession = WinHttpOpen(L"obs-spotify-sr/1.0",
                                         WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                         WINHTTP_NO_PROXY_NAME,
                                         WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) {
            QMetaObject::invokeMethod(context, [callback]() {
                callback(0, QByteArray(), "WinHttpOpen failed");
            }, Qt::QueuedConnection);
            return;
        }

        HINTERNET hConnect = WinHttpConnect(hSession, hostName, urlComp.nPort, 0);
        if (!hConnect) {
            WinHttpCloseHandle(hSession);
            QMetaObject::invokeMethod(context, [callback]() {
                callback(0, QByteArray(), "WinHttpConnect failed");
            }, Qt::QueuedConnection);
            return;
        }

        DWORD flags = (urlComp.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
        std::wstring wMethod = method.toStdWString();
        HINTERNET hRequest = WinHttpOpenRequest(hConnect, wMethod.c_str(), urlPath,
                                                nullptr, WINHTTP_NO_REFERER,
                                                WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hRequest) {
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            QMetaObject::invokeMethod(context, [callback]() {
                callback(0, QByteArray(), "WinHttpOpenRequest failed");
            }, Qt::QueuedConnection);
            return;
        }

        for (const auto &h : headers) {
            std::wstring line = (h.name + ": " + h.value + "\r\n").toStdWString();
            WinHttpAddRequestHeaders(hRequest, line.c_str(), static_cast<DWORD>(-1L),
                                     WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        }

        LPVOID bodyPtr = body.isEmpty() ? WINHTTP_NO_REQUEST_DATA
                                        : const_cast<char *>(body.constData());
        DWORD bodyLen = static_cast<DWORD>(body.size());

        BOOL sent = WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                       bodyPtr, bodyLen, bodyLen, 0);
        if (!sent || !WinHttpReceiveResponse(hRequest, nullptr)) {
            DWORD err = GetLastError();
            WinHttpCloseHandle(hRequest);
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            QMetaObject::invokeMethod(context, [callback, err]() {
                callback(0, QByteArray(), QString("Błąd sieci WinHTTP (%1)").arg(err));
            }, Qt::QueuedConnection);
            return;
        }

        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest,
                            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX,
                            &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);

        QByteArray respData;
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
            QByteArray chunk(static_cast<int>(avail), 0);
            DWORD downloaded = 0;
            if (WinHttpReadData(hRequest, chunk.data(), avail, &downloaded)) {
                respData.append(chunk.constData(), static_cast<int>(downloaded));
            }
        }

        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);

        QMetaObject::invokeMethod(context, [callback, statusCode, respData]() {
            callback(static_cast<int>(statusCode), respData, QString());
        }, Qt::QueuedConnection);
    }).detach();
}

// ==========================================
// NATYWNY KLIENT WEBSOCKET (WINDOWS WINHTTP)
// ==========================================
class WinHttpWsClient : public QObject {
    Q_OBJECT
public:
    explicit WinHttpWsClient(QObject *parent = nullptr) : QObject(parent) {}

    ~WinHttpWsClient() override { close(); }

    void open(const QUrl &url) {
        close();
        active.store(true);
        QString host = url.host();
        QString path = url.path().isEmpty() ? "/" : url.path();
        if (url.hasQuery()) path += "?" + url.query();
        INTERNET_PORT port = static_cast<INTERNET_PORT>(url.port(443));

        std::thread([this, host, path, port]() {
            HINTERNET hSession = WinHttpOpen(L"obs-spotify-sr-ws/1.0",
                                             WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                             WINHTTP_NO_PROXY_NAME,
                                             WINHTTP_NO_PROXY_BYPASS, 0);
            if (!hSession) { notifyDisconnected(); return; }

            std::wstring wHost = host.toStdWString();
            HINTERNET hConnect = WinHttpConnect(hSession, wHost.c_str(), port, 0);
            if (!hConnect) { WinHttpCloseHandle(hSession); notifyDisconnected(); return; }

            std::wstring wPath = path.toStdWString();
            HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", wPath.c_str(),
                                                    nullptr, WINHTTP_NO_REFERER,
                                                    WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                    WINHTTP_FLAG_SECURE);
            if (!hRequest) {
                WinHttpCloseHandle(hConnect);
                WinHttpCloseHandle(hSession);
                notifyDisconnected();
                return;
            }

            WinHttpSetOption(hRequest, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0);

            if (!WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                    WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
                !WinHttpReceiveResponse(hRequest, nullptr)) {
                WinHttpCloseHandle(hRequest);
                WinHttpCloseHandle(hConnect);
                WinHttpCloseHandle(hSession);
                notifyDisconnected();
                return;
            }

            HINTERNET hWs = WinHttpWebSocketCompleteUpgrade(hRequest, 0);
            WinHttpCloseHandle(hRequest);
            if (!hWs) {
                WinHttpCloseHandle(hConnect);
                WinHttpCloseHandle(hSession);
                notifyDisconnected();
                return;
            }

            currentWs.store(hWs);

            BYTE buf[8192];
            DWORD bytesRead = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE bufType;
            QByteArray msgBuf;

            while (active.load()) {
                DWORD err = WinHttpWebSocketReceive(hWs, buf, sizeof(buf), &bytesRead, &bufType);
                if (err != NO_ERROR) break;
                if (bufType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) break;

                msgBuf.append(reinterpret_cast<const char *>(buf), static_cast<int>(bytesRead));
                if (bufType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
                    bufType == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
                    QString text = QString::fromUtf8(msgBuf);
                    msgBuf.clear();
                    QMetaObject::invokeMethod(this, [this, text]() {
                        emit textMessageReceived(text);
                    }, Qt::QueuedConnection);
                }
            }

            currentWs.store(nullptr);
            WinHttpWebSocketClose(hWs, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
            WinHttpCloseHandle(hWs);
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            notifyDisconnected();
        }).detach();
    }

    void close() {
        active.store(false);
        HINTERNET hWs = currentWs.exchange(nullptr);
        if (hWs) {
            WinHttpWebSocketClose(hWs, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
        }
    }

signals:
    void textMessageReceived(const QString &msg);
    void disconnected();

private:
    void notifyDisconnected() {
        if (!active.load()) return;
        active.store(false);
        QMetaObject::invokeMethod(this, [this]() {
            emit disconnected();
        }, Qt::QueuedConnection);
    }

    std::atomic<bool> active{false};
    std::atomic<HINTERNET> currentWs{nullptr};
};

// ==========================================
// IMPLEMENTACJA OKNA USTAWIEŃ QT6
// ==========================================
SettingsDialog::SettingsDialog(QWidget *parent) : QDialog(parent) {
    setWindowTitle("Spotify Song Request - Ustawienia Pluginu");
    setMinimumWidth(480);

    auto *mainLayout = new QVBoxLayout(this);
    auto *tabs = new QTabWidget(this);

    auto *twitchTab = new QWidget();
    auto *twitchForm = new QFormLayout(twitchTab);
    editChannel = new QLineEdit();
    editBotId = new QLineEdit();
    editTwitchClientId = new QLineEdit();
    editTwitchSecret = new QLineEdit();
    editTwitchSecret->setEchoMode(QLineEdit::Password);
    editTwitchRedirect = new QLineEdit("http://localhost:3000/callback");

    twitchForm->addRow("Nazwa kanału Twitch:", editChannel);
    twitchForm->addRow("ID konta bota (numeryczne):", editBotId);
    twitchForm->addRow("Twitch Client ID:", editTwitchClientId);
    twitchForm->addRow("Twitch Client Secret:", editTwitchSecret);
    twitchForm->addRow("Twitch Redirect URI:", editTwitchRedirect);
    tabs->addTab(twitchTab, "Konfiguracja Twitch");

    auto *spotifyTab = new QWidget();
    auto *spotifyForm = new QFormLayout(spotifyTab);
    editSpotifyClientId = new QLineEdit();
    editSpotifySecret = new QLineEdit();
    editSpotifySecret->setEchoMode(QLineEdit::Password);
    editSpotifyRedirect = new QLineEdit("http://127.0.0.1:8888/callback");

    spotifyForm->addRow("Spotify Client ID:", editSpotifyClientId);
    spotifyForm->addRow("Spotify Client Secret:", editSpotifySecret);
    spotifyForm->addRow("Spotify Redirect URI:", editSpotifyRedirect);
    tabs->addTab(spotifyTab, "Konfiguracja Spotify");

    mainLayout->addWidget(tabs);

    auto *ctrlGroup = new QGroupBox("Sterowanie i Status");
    auto *ctrlLayout = new QVBoxLayout(ctrlGroup);

    chkAutoStart = new QCheckBox("Uruchamiaj bota automatycznie przy starcie OBS");
    lblStatus = new QLabel("Status: Zatrzymany");
    lblStatus->setStyleSheet("font-weight: bold; color: #aaaaaa;");

    auto *btnRow = new QHBoxLayout();
    btnStart = new QPushButton("▶ Uruchom Bota");
    btnStop = new QPushButton("⏹ Zatrzymaj");
    btnReset = new QPushButton("🔄 Resetuj Tokeny");
    btnSave = new QPushButton("💾 Zapisz");

    btnRow->addWidget(btnStart);
    btnRow->addWidget(btnStop);
    btnRow->addWidget(btnReset);
    btnRow->addWidget(btnSave);

    ctrlLayout->addWidget(chkAutoStart);
    ctrlLayout->addWidget(lblStatus);
    ctrlLayout->addLayout(btnRow);
    mainLayout->addWidget(ctrlGroup);

    connect(btnSave, &QPushButton::clicked, this, [this]() { emit settingsSaved(); });
    connect(btnStart, &QPushButton::clicked, this, [this]() {
        emit settingsSaved();
        emit startRequested();
    });
    connect(btnStop, &QPushButton::clicked, this, [this]() { emit stopRequested(); });
    connect(btnReset, &QPushButton::clicked, this, [this]() { emit resetTokensRequested(); });
}

void SettingsDialog::loadFromJson(const QJsonObject &cfg) {
    editChannel->setText(cfg["twitch_channel"].toString());
    editBotId->setText(cfg["twitch_bot_id"].toString());
    editTwitchClientId->setText(cfg["twitch_client_id"].toString());
    editTwitchSecret->setText(cfg["twitch_client_secret"].toString());
    if (!cfg["twitch_redirect_uri"].toString().isEmpty())
        editTwitchRedirect->setText(cfg["twitch_redirect_uri"].toString());

    editSpotifyClientId->setText(cfg["spotify_client_id"].toString());
    editSpotifySecret->setText(cfg["spotify_client_secret"].toString());
    if (!cfg["spotify_redirect_uri"].toString().isEmpty())
        editSpotifyRedirect->setText(cfg["spotify_redirect_uri"].toString());

    chkAutoStart->setChecked(cfg["auto_start"].toBool(false));
}

QJsonObject SettingsDialog::saveToJson(const QJsonObject &existingCfg) const {
    QJsonObject out = existingCfg;
    out["twitch_channel"] = editChannel->text().trimmed();
    out["twitch_bot_id"] = editBotId->text().trimmed();
    out["twitch_client_id"] = editTwitchClientId->text().trimmed();
    out["twitch_client_secret"] = editTwitchSecret->text().trimmed();
    out["twitch_redirect_uri"] = editTwitchRedirect->text().trimmed();

    out["spotify_client_id"] = editSpotifyClientId->text().trimmed();
    out["spotify_client_secret"] = editSpotifySecret->text().trimmed();
    out["spotify_redirect_uri"] = editSpotifyRedirect->text().trimmed();
    out["auto_start"] = chkAutoStart->isChecked();
    return out;
}

void SettingsDialog::setStatusText(const QString &status, bool isError) {
    lblStatus->setText("Status: " + status);
    lblStatus->setStyleSheet(isError ? "font-weight: bold; color: #ff5555;"
                                     : "font-weight: bold; color: #55ff55;");
}

// ==========================================
// SILNIK BOTA TWITCH + SPOTIFY (C++ / WINHTTP)
// ==========================================
struct RequestedTrack {
    QString id;
    QString title;
    QString requester;
};

class SpotifySRCore : public QObject {
    Q_OBJECT

public:
    QJsonObject config;
    SettingsDialog *dialog = nullptr;
    WinHttpWsClient *twitchWs = nullptr;
    QTcpServer *oauthServer = nullptr;

    QString broadcasterId;
    QString wsSessionId;
    QList<RequestedTrack> requestedTracks;
    bool running = false;

    explicit SpotifySRCore(QObject *parent = nullptr) : QObject(parent) {
        twitchWs = new WinHttpWsClient(this);

        connect(twitchWs, &WinHttpWsClient::textMessageReceived, this, &SpotifySRCore::onTwitchWsMessage);
        connect(twitchWs, &WinHttpWsClient::disconnected, this, [this]() {
            if (running) {
                QTimer::singleShot(3000, this, [this]() {
                    if (running) twitchWs->open(QUrl("wss://eventsub.wss.twitch.tv/ws"));
                });
            }
        });
    }

    QString getConfigPath() {
        char *dir = obs_module_config_path("");
        QDir().mkpath(QString::fromUtf8(dir));
        bfree(dir);
        char *full = obs_module_config_path("token_spotify.json");
        QString path = QString::fromUtf8(full);
        bfree(full);
        return path;
    }

    void loadConfig() {
        QFile file(getConfigPath());
        if (file.open(QIODevice::ReadOnly)) {
            config = QJsonDocument::fromJson(file.readAll()).object();
            file.close();
        }
    }

    void saveConfig() {
        QFile file(getConfigPath());
        if (file.open(QIODevice::WriteOnly)) {
            file.write(QJsonDocument(config).toJson(QJsonDocument::Indented));
            file.close();
        }
    }

    void start() {
        if (running) return;
        loadConfig();
        if (config["twitch_channel"].toString().isEmpty() ||
            config["twitch_client_id"].toString().isEmpty() ||
            config["spotify_client_id"].toString().isEmpty()) {
            if (dialog) dialog->setStatusText("Uzupełnij wszystkie klucze API!", true);
            return;
        }
        running = true;
        if (dialog) dialog->setStatusText("Łączenie z Twitch i Spotify...");
        ensureTwitchAuth();
    }

    void stop() {
        running = false;
        twitchWs->close();
        if (oauthServer) {
            oauthServer->close();
            oauthServer->deleteLater();
            oauthServer = nullptr;
        }
        if (dialog) dialog->setStatusText("Zatrzymany", true);
    }

    void resetTokens() {
        stop();
        config["access_token"] = "";
        config["refresh_token"] = "";
        config["spotify_access_token"] = "";
        config["spotify_refresh_token"] = "";
        saveConfig();
        if (dialog) dialog->setStatusText("Tokeny wyczyszczone. Kliknij Uruchom.", true);
    }

    // --- AUTORYZACJA OAUTH (TWITCH & SPOTIFY) ---
    void ensureTwitchAuth() {
        QString token = config["access_token"].toString();
        if (token.isEmpty()) {
            startOAuthFlow(true);
            return;
        }
        winHttpAsyncRequest(this, "GET", "https://id.twitch.tv/oauth2/validate",
            {{"Authorization", "OAuth " + token}}, QByteArray(),
            [this](int code, const QByteArray &, const QString &) {
                if (!running) return;
                if (code == 200) ensureSpotifyAuth();
                else refreshTwitchToken();
            });
    }

    void refreshTwitchToken() {
        QUrlQuery body;
        body.addQueryItem("grant_type", "refresh_token");
        body.addQueryItem("refresh_token", config["refresh_token"].toString());
        body.addQueryItem("client_id", config["twitch_client_id"].toString());
        body.addQueryItem("client_secret", config["twitch_client_secret"].toString());

        winHttpAsyncRequest(this, "POST", "https://id.twitch.tv/oauth2/token",
            {{"Content-Type", "application/x-www-form-urlencoded"}},
            body.toString(QUrl::FullyEncoded).toUtf8(),
            [this](int code, const QByteArray &raw, const QString &) {
                if (!running) return;
                if (code == 200) {
                    auto obj = QJsonDocument::fromJson(raw).object();
                    config["access_token"] = obj["access_token"].toString();
                    config["refresh_token"] = obj["refresh_token"].toString();
                    saveConfig();
                    ensureSpotifyAuth();
                } else {
                    startOAuthFlow(true);
                }
            });
    }

    void ensureSpotifyAuth() {
        if (config["spotify_access_token"].toString().isEmpty()) {
            startOAuthFlow(false);
            return;
        }
        refreshSpotifyToken([this](bool ok) {
            if (!running) return;
            if (ok) fetchBroadcasterIdAndConnect();
            else startOAuthFlow(false);
        });
    }

    void refreshSpotifyToken(std::function<void(bool)> callback) {
        QByteArray auth = (config["spotify_client_id"].toString() + ":" +
                           config["spotify_client_secret"].toString()).toUtf8().toBase64();
        QUrlQuery body;
        body.addQueryItem("grant_type", "refresh_token");
        body.addQueryItem("refresh_token", config["spotify_refresh_token"].toString());

        winHttpAsyncRequest(this, "POST", "https://accounts.spotify.com/api/token",
            {{"Content-Type", "application/x-www-form-urlencoded"},
             {"Authorization", "Basic " + QString::fromLatin1(auth)}},
            body.toString(QUrl::FullyEncoded).toUtf8(),
            [this, callback](int code, const QByteArray &raw, const QString &) {
                if (code == 200) {
                    auto obj = QJsonDocument::fromJson(raw).object();
                    config["spotify_access_token"] = obj["access_token"].toString();
                    if (obj.contains("refresh_token"))
                        config["spotify_refresh_token"] = obj["refresh_token"].toString();
                    saveConfig();
                    callback(true);
                } else {
                    callback(false);
                }
            });
    }

    void startOAuthFlow(bool isTwitch) {
        if (oauthServer) {
            oauthServer->close();
            oauthServer->deleteLater();
        }
        oauthServer = new QTcpServer(this);
        QUrl redirectUrl(isTwitch ? config["twitch_redirect_uri"].toString()
                                  : config["spotify_redirect_uri"].toString());
        quint16 port = static_cast<quint16>(redirectUrl.port(isTwitch ? 3000 : 8888));

        if (!oauthServer->listen(QHostAddress::Any, port)) {
            if (dialog) dialog->setStatusText("Błąd otwarcia portu OAuth!", true);
            running = false;
            return;
        }

        connect(oauthServer, &QTcpServer::newConnection, this, [this, isTwitch, redirectUrl]() {
            QTcpSocket *sock = oauthServer->nextPendingConnection();
            connect(sock, &QTcpSocket::readyRead, this, [this, sock, isTwitch, redirectUrl]() {
                QString request = QString::fromUtf8(sock->readAll());
                QRegularExpression re("GET [^?]+\\?code=([^&\\s]+)");
                auto match = re.match(request);

                QString html = "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n\r\n"
                               "Autoryzacja zakonczona! Wroc do OBS Studio.";
                sock->write(html.toUtf8());
                sock->flush();
                sock->disconnectFromHost();

                if (match.hasMatch()) {
                    QString code = match.captured(1);
                    oauthServer->close();
                    exchangeCodeForToken(isTwitch, code, redirectUrl.toString());
                }
            });
        });

        QUrl authUrl(isTwitch ? "https://id.twitch.tv/oauth2/authorize"
                              : "https://accounts.spotify.com/authorize");
        QUrlQuery q;
        q.addQueryItem("client_id", isTwitch ? config["twitch_client_id"].toString()
                                             : config["spotify_client_id"].toString());
        q.addQueryItem("redirect_uri", redirectUrl.toString());
        q.addQueryItem("response_type", "code");
        q.addQueryItem("scope", isTwitch
            ? "user:read:chat user:write:chat user:bot"
            : "user-modify-playback-state user-read-playback-state user-read-currently-playing");
        authUrl.setQuery(q);

        if (dialog) dialog->setStatusText(isTwitch ? "Zaloguj Twitch w przeglądarce..."
                                                   : "Zaloguj Spotify w przeglądarce...");
        QDesktopServices::openUrl(authUrl);
    }

    void exchangeCodeForToken(bool isTwitch, const QString &code, const QString &redirectUri) {
        QString tokenUrl = isTwitch ? "https://id.twitch.tv/oauth2/token"
                                    : "https://accounts.spotify.com/api/token";
        QUrlQuery body;
        body.addQueryItem("grant_type", "authorization_code");
        body.addQueryItem("code", code);
        body.addQueryItem("redirect_uri", redirectUri);
        body.addQueryItem("client_id", isTwitch ? config["twitch_client_id"].toString()
                                                : config["spotify_client_id"].toString());
        body.addQueryItem("client_secret", isTwitch ? config["twitch_client_secret"].toString()
                                                    : config["spotify_client_secret"].toString());

        winHttpAsyncRequest(this, "POST", tokenUrl,
            {{"Content-Type", "application/x-www-form-urlencoded"}},
            body.toString(QUrl::FullyEncoded).toUtf8(),
            [this, isTwitch](int httpCode, const QByteArray &raw, const QString &errStr) {
                if (!running) return;
                if (httpCode != 200) {
                    QString err = QString("Błąd tokenu %1 (HTTP %2): %3")
                                      .arg(isTwitch ? "Twitch" : "Spotify")
                                      .arg(httpCode)
                                      .arg(errStr.isEmpty() ? QString::fromUtf8(raw) : errStr);
                    if (dialog) dialog->setStatusText(err, true);
                    running = false;
                    return;
                }
                auto obj = QJsonDocument::fromJson(raw).object();
                if (isTwitch) {
                    config["access_token"] = obj["access_token"].toString();
                    config["refresh_token"] = obj["refresh_token"].toString();
                    saveConfig();
                    ensureSpotifyAuth();
                } else {
                    config["spotify_access_token"] = obj["access_token"].toString();
                    config["spotify_refresh_token"] = obj["refresh_token"].toString();
                    saveConfig();
                    fetchBroadcasterIdAndConnect();
                }
            });
    }

    // --- TWITCH EVENTSUB WEBSOCKET ---
    void fetchBroadcasterIdAndConnect() {
        QUrl url("https://api.twitch.tv/helix/users");
        QUrlQuery q;
        q.addQueryItem("login", config["twitch_channel"].toString().toLower());
        url.setQuery(q);

        winHttpAsyncRequest(this, "GET", url.toString(),
            {{"Client-ID", config["twitch_client_id"].toString()},
             {"Authorization", "Bearer " + config["access_token"].toString()}},
            QByteArray(),
            [this](int httpCode, const QByteArray &raw, const QString &errStr) {
                if (!running) return;
                if (httpCode != 200) {
                    QString err = QString("Błąd Twitch API (HTTP %1): %2")
                                      .arg(httpCode)
                                      .arg(errStr.isEmpty() ? QString::fromUtf8(raw) : errStr);
                    if (dialog) dialog->setStatusText(err, true);
                    running = false;
                    return;
                }
                auto data = QJsonDocument::fromJson(raw).object()["data"].toArray();
                if (data.isEmpty()) {
                    if (dialog) dialog->setStatusText("Kanał '" + config["twitch_channel"].toString() + "' nie istnieje!", true);
                    running = false;
                    return;
                }
                broadcasterId = data[0].toObject()["id"].toString();
                twitchWs->open(QUrl("wss://eventsub.wss.twitch.tv/ws"));
            });
    }

    void onTwitchWsMessage(const QString &msg) {
        auto root = QJsonDocument::fromJson(msg.toUtf8()).object();
        QString msgType = root["metadata"].toObject()["message_type"].toString();

        if (msgType == "session_welcome") {
            wsSessionId = root["payload"].toObject()["session"].toObject()["id"].toString();
            subscribeChatEvents();
        } else if (msgType == "notification") {
            auto event = root["payload"].toObject()["event"].toObject();
            QString chatter = event["chatter_user_name"].toString();
            QString text = event["message"].toObject()["text"].toString().trimmed();

            bool isModOrBroadcaster = false;
            auto badges = event["badges"].toArray();
            for (const auto &b : badges) {
                QString setId = b.toObject()["set_id"].toString();
                if (setId == "broadcaster" || setId == "moderator") isModOrBroadcaster = true;
            }
            handleChatCommand(chatter, text, isModOrBroadcaster);
        }
    }

    void subscribeChatEvents() {
        QJsonObject cond;
        cond["broadcaster_user_id"] = broadcasterId;
        cond["user_id"] = config["twitch_bot_id"].toString();

        QJsonObject transport;
        transport["method"] = "websocket";
        transport["session_id"] = wsSessionId;

        QJsonObject body;
        body["type"] = "channel.chat.message";
        body["version"] = "1";
        body["condition"] = cond;
        body["transport"] = transport;

        winHttpAsyncRequest(this, "POST", "https://api.twitch.tv/helix/eventsub/subscriptions",
            {{"Content-Type", "application/json"},
             {"Client-ID", config["twitch_client_id"].toString()},
             {"Authorization", "Bearer " + config["access_token"].toString()}},
            QJsonDocument(body).toJson(),
            [this](int code, const QByteArray &raw, const QString &) {
                if (!running) return;
                if (code == 202 || code == 200) {
                    if (dialog) dialog->setStatusText("Aktywny i połączony z czatem!");
                    blog(LOG_INFO, "[obs-spotify-sr] Połączono z czatem Twitch!");
                } else {
                    if (dialog) dialog->setStatusText(QString("Błąd EventSub (HTTP %1): %2")
                        .arg(code).arg(QString::fromUtf8(raw)), true);
                }
            });
    }

    void sendChatMessage(const QString &message) {
        QJsonObject body;
        body["broadcaster_id"] = broadcasterId;
        body["sender_id"] = config["twitch_bot_id"].toString();
        body["message"] = message.left(490);

        winHttpAsyncRequest(this, "POST", "https://api.twitch.tv/helix/chat/messages",
            {{"Content-Type", "application/json"},
             {"Client-ID", config["twitch_client_id"].toString()},
             {"Authorization", "Bearer " + config["access_token"].toString()}},
            QJsonDocument(body).toJson(),
            [](int, const QByteArray &, const QString &) {});
    }

    // --- OBSŁUGA KOMEND CZATU ---
    void handleChatCommand(const QString &user, const QString &text, bool isMod) {
        if (!text.startsWith('!')) return;
        QStringList parts = text.split(' ', Qt::SkipEmptyParts);
        QString cmd = parts[0].toLower();

        if (cmd == "!sr") {
            if (parts.size() < 2) {
                sendChatMessage("@" + user + " Podaj link do Spotify! Użycie: !sr <link>");
                return;
            }
            QRegularExpression re("(?:track/|spotify:track:)([a-zA-Z0-9]{22})");
            auto m = re.match(parts[1]);
            if (!m.hasMatch()) {
                sendChatMessage("@" + user + " Nieprawidłowy link do utworu Spotify.");
                return;
            }
            addTrackToSpotify(user, m.captured(1));
        } else if (cmd == "!queue" || cmd == "!kolejka" || cmd == "!q") {
            showQueueOnChat(user);
        } else if (isMod) {
            if (cmd == "!skip" || cmd == "!next") {
                spotifySimpleAction("POST", "https://api.spotify.com/v1/me/player/next",
                                    "@" + user + " Pominięto utwór ⏭️");
                if (!requestedTracks.isEmpty()) requestedTracks.removeFirst();
            } else if (cmd == "!pause") {
                spotifySimpleAction("PUT", "https://api.spotify.com/v1/me/player/pause",
                                    "@" + user + " Wstrzymano odtwarzanie ⏸️");
            } else if (cmd == "!play" || cmd == "!resume") {
                spotifySimpleAction("PUT", "https://api.spotify.com/v1/me/player/play",
                                    "@" + user + " Wznowiono odtwarzanie ▶️");
            } else if (cmd == "!prev" || cmd == "!back") {
                spotifySimpleAction("POST", "https://api.spotify.com/v1/me/player/previous",
                                    "@" + user + " Cofnięto utwór ⏮️");
            } else if (cmd == "!stop" || cmd == "!clear") {
                clearQueueAndStop(user);
            }
        }
    }

    QList<HttpHeader> spotifyHeaders() const {
        return {{"Authorization", "Bearer " + config["spotify_access_token"].toString()}};
    }

    void spotifySimpleAction(const QString &verb, const QString &url, const QString &replyMsg) {
        refreshSpotifyToken([this, verb, url, replyMsg](bool ok) {
            if (!ok) return;
            winHttpAsyncRequest(this, verb, url, spotifyHeaders(), QByteArray(),
                [this, replyMsg](int code, const QByteArray &, const QString &) {
                    if (code >= 200 && code < 300) sendChatMessage(replyMsg);
                });
        });
    }

    void addTrackToSpotify(const QString &user, const QString &trackId) {
        refreshSpotifyToken([this, user, trackId](bool ok) {
            if (!ok) return;
            winHttpAsyncRequest(this, "GET", "https://api.spotify.com/v1/tracks/" + trackId,
                spotifyHeaders(), QByteArray(),
                [this, user, trackId](int code, const QByteArray &raw, const QString &) {
                    if (code != 200) return;
                    auto trackObj = QJsonDocument::fromJson(raw).object();
                    QString title = trackObj["artists"].toArray()[0].toObject()["name"].toString() +
                                    " - " + trackObj["name"].toString();
                    QString uri = trackObj["uri"].toString();

                    QUrl qUrl("https://api.spotify.com/v1/me/player/queue");
                    QUrlQuery q;
                    q.addQueryItem("uri", uri);
                    qUrl.setQuery(q);

                    winHttpAsyncRequest(this, "POST", qUrl.toString(), spotifyHeaders(), QByteArray(),
                        [this, user, trackId, title](int status, const QByteArray &, const QString &) {
                            if (status == 404) {
                                sendChatMessage("@" + user + " Błąd: Brak aktywnego odtwarzacza Spotify.");
                                return;
                            }
                            requestedTracks.append({trackId, title, user});
                            QTimer::singleShot(500, this, [this, user, trackId, title]() {
                                calculateWaitTimeAndAnnounce(user, trackId, title);
                            });
                        });
                });
        });
    }

    void calculateWaitTimeAndAnnounce(const QString &user, const QString &trackId, const QString &title) {
        winHttpAsyncRequest(this, "GET", "https://api.spotify.com/v1/me/player/queue",
            spotifyHeaders(), QByteArray(),
            [this, user, trackId, title](int code, const QByteArray &raw, const QString &) {
                if (code != 200) return;
                auto root = QJsonDocument::fromJson(raw).object();
                auto curr = root["currently_playing"].toObject();
                auto queue = root["queue"].toArray();

                qint64 waitMs = curr["duration_ms"].toInteger(0);
                int pos = static_cast<int>(queue.size());
                for (int i = static_cast<int>(queue.size()) - 1; i >= 0; --i) {
                    if (queue[i].toObject()["id"].toString() == trackId) {
                        pos = i + 1;
                        for (int j = 0; j < i; ++j)
                            waitMs += queue[j].toObject()["duration_ms"].toInteger(0);
                        break;
                    }
                }
                int mins = static_cast<int>(std::ceil(waitMs / 60000.0));
                sendChatMessage(QString("@%1 Dodano: %2 | Pozycja: #%3 | Zagra za: ok. %4 min")
                                    .arg(user, title).arg(pos).arg(mins));
            });
    }

    void showQueueOnChat(const QString &user) {
        if (requestedTracks.isEmpty()) {
            sendChatMessage("@" + user + " Kolejka życzeń jest pusta! Użyj !sr <link>");
            return;
        }
        QStringList items;
        for (int i = 0; i < requestedTracks.size(); ++i) {
            items << QString("#%1 %2 (@%3)").arg(i + 1).arg(requestedTracks[i].title, requestedTracks[i].requester);
        }
        sendChatMessage("@" + user + " Kolejka: " + items.join(" | "));
    }

    void clearQueueAndStop(const QString &user) {
        int count = std::min<int>(static_cast<int>(requestedTracks.size()), 25);
        requestedTracks.clear();
        refreshSpotifyToken([this, user, count](bool ok) {
            if (!ok) return;
            for (int i = 0; i < count; ++i) {
                QTimer::singleShot(i * 250, this, [this]() {
                    winHttpAsyncRequest(this, "POST", "https://api.spotify.com/v1/me/player/next",
                                        spotifyHeaders(), QByteArray(), [](int, const QByteArray &, const QString &) {});
                });
            }
            QTimer::singleShot((count + 1) * 250, this, [this, user]() {
                winHttpAsyncRequest(this, "PUT", "https://api.spotify.com/v1/me/player/pause",
                                    spotifyHeaders(), QByteArray(), [](int, const QByteArray &, const QString &) {});
                sendChatMessage("@" + user + " Kolejka wyczyszczona, odtwarzanie zatrzymane ⏹️");
            });
        });
    }
};

// ==========================================
// CYKL ŻYCIA MODUŁU OBS
// ==========================================
static SpotifySRCore *g_core = nullptr;

bool obs_module_load(void) {
    g_core = new SpotifySRCore();
    g_core->loadConfig();

    auto *mainWin = static_cast<QMainWindow *>(obs_frontend_get_main_window());
    g_core->dialog = new SettingsDialog(mainWin);
    g_core->dialog->loadFromJson(g_core->config);

    QObject::connect(g_core->dialog, &SettingsDialog::settingsSaved, []() {
        g_core->config = g_core->dialog->saveToJson(g_core->config);
        g_core->saveConfig();
    });
    QObject::connect(g_core->dialog, &SettingsDialog::startRequested, []() { g_core->start(); });
    QObject::connect(g_core->dialog, &SettingsDialog::stopRequested, []() { g_core->stop(); });
    QObject::connect(g_core->dialog, &SettingsDialog::resetTokensRequested, []() { g_core->resetTokens(); });

    auto *action = static_cast<QAction *>(obs_frontend_add_tools_menu_qaction("Spotify Song Request"));
    QObject::connect(action, &QAction::triggered, []() {
        g_core->dialog->loadFromJson(g_core->config);
        g_core->dialog->show();
        g_core->dialog->raise();
        g_core->dialog->activateWindow();
    });

    if (g_core->config["auto_start"].toBool(false)) {
        QTimer::singleShot(2000, []() { g_core->start(); });
    }

    blog(LOG_INFO, "[obs-spotify-sr] Załadowano natywny plugin Spotify Song Request (WinHTTP).");
    return true;
}

void obs_module_unload(void) {
    if (g_core) {
        g_core->stop();
        delete g_core;
        g_core = nullptr;
    }
}

#include "plugin-main.moc"
