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
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QUrl>
#include <QUrlQuery>
#include <QTcpServer>
#include <QTcpSocket>
#include <QSslSocket>
#include <QDesktopServices>
#include <QRegularExpression>
#include <QRandomGenerator>
#include <QTimer>
#include <QList>
#include <QSslSocket>
#include <cmath>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-spotify-sr", "pl-PL")

// ==========================================
// LEKKI KLIENT WEBSOCKET (RFC 6455) NA QSSLSOCKET
// ==========================================
class SimpleTwitchWs : public QObject {
    Q_OBJECT
public:
    explicit SimpleTwitchWs(QObject *parent = nullptr) : QObject(parent) {
        socket = new QSslSocket(this);
        connect(socket, &QSslSocket::encrypted, this, &SimpleTwitchWs::onEncrypted);
        connect(socket, &QSslSocket::readyRead, this, &SimpleTwitchWs::onReadyRead);
        connect(socket, &QSslSocket::disconnected, this, [this]() {
            handshakeDone = false;
            buffer.clear();
            emit disconnected();
        });
    }

    void open(const QUrl &url) {
        targetUrl = url;
        handshakeDone = false;
        buffer.clear();
        socket->abort();
        socket->connectToHostEncrypted(url.host(), url.port(443));
    }

    void close() {
        handshakeDone = false;
        if (socket->state() != QAbstractSocket::UnconnectedState) {
            socket->disconnectFromHost();
        }
    }

    bool isValid() const {
        return handshakeDone && socket->state() == QAbstractSocket::ConnectedState;
    }

signals:
    void textMessageReceived(const QString &msg);
    void disconnected();

private slots:
    void onEncrypted() {
        QByteArray nonce(16, 0);
        for (int i = 0; i < 16; ++i)
            nonce[i] = static_cast<char>(QRandomGenerator::global()->bounded(256));
        QByteArray key = nonce.toBase64();

        QString path = targetUrl.path().isEmpty() ? "/" : targetUrl.path();
        if (targetUrl.hasQuery()) path += "?" + targetUrl.query();

        QByteArray req;
        req += "GET " + path.toUtf8() + " HTTP/1.1\r\n";
        req += "Host: " + targetUrl.host().toUtf8() + "\r\n";
        req += "Upgrade: websocket\r\n";
        req += "Connection: Upgrade\r\n";
        req += "Sec-WebSocket-Key: " + key + "\r\n";
        req += "Sec-WebSocket-Version: 13\r\n\r\n";
        socket->write(req);
    }

    void onReadyRead() {
        buffer.append(socket->readAll());
        if (!handshakeDone) {
            int idx = buffer.indexOf("\r\n\r\n");
            if (idx == -1) return;
            QByteArray header = buffer.left(idx);
            buffer.remove(0, idx + 4);
            if (header.contains("101")) {
                handshakeDone = true;
            } else {
                socket->disconnectFromHost();
                return;
            }
        }
        parseFrames();
    }

private:
    void sendControlFrame(quint8 opcode, const QByteArray &payload) {
        QByteArray frame;
        frame.append(static_cast<char>(0x80 | opcode));
        quint8 len = static_cast<quint8>(payload.size());
        frame.append(static_cast<char>(0x80 | len));
        quint8 mask[4];
        for (int i = 0; i < 4; ++i) {
            mask[i] = static_cast<quint8>(QRandomGenerator::global()->bounded(256));
            frame.append(static_cast<char>(mask[i]));
        }
        for (int i = 0; i < payload.size(); ++i) {
            frame.append(static_cast<char>(static_cast<quint8>(payload[i]) ^ mask[i % 4]));
        }
        socket->write(frame);
    }

    void parseFrames() {
        while (buffer.size() >= 2) {
            quint8 b0 = static_cast<quint8>(buffer[0]);
            quint8 b1 = static_cast<quint8>(buffer[1]);
            quint8 opcode = b0 & 0x0F;
            bool masked = (b1 & 0x80) != 0;
            quint64 payloadLen = b1 & 0x7F;
            int offset = 2;

            if (payloadLen == 126) {
                if (buffer.size() < 4) return;
                payloadLen = (static_cast<quint8>(buffer[2]) << 8) | static_cast<quint8>(buffer[3]);
                offset = 4;
            } else if (payloadLen == 127) {
                if (buffer.size() < 10) return;
                payloadLen = 0;
                for (int i = 0; i < 8; ++i)
                    payloadLen = (payloadLen << 8) | static_cast<quint8>(buffer[2 + i]);
                offset = 10;
            }

            if (masked) {
                if (buffer.size() < offset + 4) return;
                offset += 4;
            }

            if (static_cast<quint64>(buffer.size()) < static_cast<quint64>(offset) + payloadLen) return;

            QByteArray payload = buffer.mid(offset, static_cast<int>(payloadLen));
            buffer.remove(0, offset + static_cast<int>(payloadLen));

            if (opcode == 0x1) { // Text frame
                emit textMessageReceived(QString::fromUtf8(payload));
            } else if (opcode == 0x9) { // Ping -> Pong
                sendControlFrame(0xA, payload);
            } else if (opcode == 0x8) { // Close
                sendControlFrame(0x8, QByteArray());
                socket->disconnectFromHost();
                return;
            }
        }
    }

    QSslSocket *socket = nullptr;
    QUrl targetUrl;
    QByteArray buffer;
    bool handshakeDone = false;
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
// SILNIK BOTA TWITCH + SPOTIFY (C++ / QT6)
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
    QNetworkAccessManager *nam = nullptr;
    SimpleTwitchWs *twitchWs = nullptr;
    QTcpServer *oauthServer = nullptr;

    QString broadcasterId;
    QString wsSessionId;
    QList<RequestedTrack> requestedTracks;
    bool running = false;

    explicit SpotifySRCore(QObject *parent = nullptr) : QObject(parent) {
        nam = new QNetworkAccessManager(this);
        twitchWs = new SimpleTwitchWs(this);

        connect(twitchWs, &SimpleTwitchWs::textMessageReceived, this, &SpotifySRCore::onTwitchWsMessage);
        connect(twitchWs, &SimpleTwitchWs::disconnected, this, [this]() {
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
        if (twitchWs->isValid()) twitchWs->close();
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
        QNetworkRequest req(QUrl("https://id.twitch.tv/oauth2/validate"));
        req.setRawHeader("Authorization", ("OAuth " + token).toUtf8());
        auto *reply = nam->get(req);
        connect(reply, &QNetworkReply::finished, this, [this, reply]() {
            reply->deleteLater();
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200) {
                ensureSpotifyAuth();
            } else {
                refreshTwitchToken();
            }
        });
    }

    void refreshTwitchToken() {
        QNetworkRequest req(QUrl("https://id.twitch.tv/oauth2/token"));
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");
        QUrlQuery body;
        body.addQueryItem("grant_type", "refresh_token");
        body.addQueryItem("refresh_token", config["refresh_token"].toString());
        body.addQueryItem("client_id", config["twitch_client_id"].toString());
        body.addQueryItem("client_secret", config["twitch_client_secret"].toString());

        auto *reply = nam->post(req, body.toString(QUrl::FullyEncoded).toUtf8());
        connect(reply, &QNetworkReply::finished, this, [this, reply]() {
            reply->deleteLater();
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200) {
                auto obj = QJsonDocument::fromJson(reply->readAll()).object();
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
            if (ok) fetchBroadcasterIdAndConnect();
            else startOAuthFlow(false);
        });
    }

    void refreshSpotifyToken(std::function<void(bool)> callback) {
        QNetworkRequest req(QUrl("https://accounts.spotify.com/api/token"));
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");
        QByteArray auth = (config["spotify_client_id"].toString() + ":" +
                           config["spotify_client_secret"].toString()).toUtf8().toBase64();
        req.setRawHeader("Authorization", "Basic " + auth);

        QUrlQuery body;
        body.addQueryItem("grant_type", "refresh_token");
        body.addQueryItem("refresh_token", config["spotify_refresh_token"].toString());

        auto *reply = nam->post(req, body.toString(QUrl::FullyEncoded).toUtf8());
        connect(reply, &QNetworkReply::finished, this, [this, reply, callback]() {
            reply->deleteLater();
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200) {
                auto obj = QJsonDocument::fromJson(reply->readAll()).object();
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
    QUrl tokenUrl(isTwitch ? "https://id.twitch.tv/oauth2/token"
                           : "https://accounts.spotify.com/api/token");
    QNetworkRequest req(tokenUrl);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");

    QUrlQuery body;
    body.addQueryItem("grant_type", "authorization_code");
    body.addQueryItem("code", code);
    body.addQueryItem("redirect_uri", redirectUri);
    body.addQueryItem("client_id", isTwitch ? config["twitch_client_id"].toString()
                                            : config["spotify_client_id"].toString());
    body.addQueryItem("client_secret", isTwitch ? config["twitch_client_secret"].toString()
                                                : config["spotify_client_secret"].toString());

    auto *reply = nam->post(req, body.toString(QUrl::FullyEncoded).toUtf8());
    connect(reply, &QNetworkReply::finished, this, [this, reply, isTwitch]() {
        reply->deleteLater();
        int httpCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QByteArray raw = reply->readAll();
        if (httpCode != 200) {
            QString err = QString("Błąd tokenu %1 (HTTP %2): %3")
                              .arg(isTwitch ? "Twitch" : "Spotify")
                              .arg(httpCode)
                              .arg(reply->errorString());
            blog(LOG_WARNING, "[obs-spotify-sr] %s | %s", err.toUtf8().constData(), raw.constData());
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

void fetchBroadcasterIdAndConnect() {
    QUrl url("https://api.twitch.tv/helix/users");
    QUrlQuery q;
    q.addQueryItem("login", config["twitch_channel"].toString().toLower());
    url.setQuery(q);

    QNetworkRequest req(url);
    req.setRawHeader("Client-ID", config["twitch_client_id"].toString().toUtf8());
    req.setRawHeader("Authorization", ("Bearer " + config["access_token"].toString()).toUtf8());

    auto *reply = nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        int httpCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QByteArray raw = reply->readAll();
        if (httpCode != 200) {
            QString err = QString("Błąd Twitch API (HTTP %1): %2")
                              .arg(httpCode)
                              .arg(reply->errorString());
            blog(LOG_WARNING, "[obs-spotify-sr] %s | %s", err.toUtf8().constData(), raw.constData());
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
        QNetworkRequest req(QUrl("https://api.twitch.tv/helix/eventsub/subscriptions"));
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        req.setRawHeader("Client-ID", config["twitch_client_id"].toString().toUtf8());
        req.setRawHeader("Authorization", ("Bearer " + config["access_token"].toString()).toUtf8());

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

        auto *reply = nam->post(req, QJsonDocument(body).toJson());
        connect(reply, &QNetworkReply::finished, this, [this, reply]() {
            reply->deleteLater();
            int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (code == 202 || code == 200) {
                if (dialog) dialog->setStatusText("Aktywny i połączony z czatem!");
                blog(LOG_INFO, "[obs-spotify-sr] Połączono z czatem Twitch!");
            } else {
                if (dialog) dialog->setStatusText("Błąd subskrypcji EventSub!", true);
            }
        });
    }

    void sendChatMessage(const QString &message) {
        QNetworkRequest req(QUrl("https://api.twitch.tv/helix/chat/messages"));
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        req.setRawHeader("Client-ID", config["twitch_client_id"].toString().toUtf8());
        req.setRawHeader("Authorization", ("Bearer " + config["access_token"].toString()).toUtf8());

        QJsonObject body;
        body["broadcaster_id"] = broadcasterId;
        body["sender_id"] = config["twitch_bot_id"].toString();
        body["message"] = message.left(490);
        nam->post(req, QJsonDocument(body).toJson());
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

    QNetworkRequest makeSpotifyRequest(const QString &url) {
        QNetworkRequest req((QUrl(url)));
        req.setRawHeader("Authorization", ("Bearer " + config["spotify_access_token"].toString()).toUtf8());
        return req;
    }

    void spotifySimpleAction(const QByteArray &verb, const QString &url, const QString &replyMsg) {
        refreshSpotifyToken([this, verb, url, replyMsg](bool ok) {
            if (!ok) return;
            auto req = makeSpotifyRequest(url);
            auto *reply = nam->sendCustomRequest(req, verb);
            connect(reply, &QNetworkReply::finished, this, [this, reply, replyMsg]() {
                reply->deleteLater();
                int code = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
                if (code >= 200 && code < 300) sendChatMessage(replyMsg);
            });
        });
    }

    void addTrackToSpotify(const QString &user, const QString &trackId) {
        refreshSpotifyToken([this, user, trackId](bool ok) {
            if (!ok) return;
            auto *infoReply = nam->get(makeSpotifyRequest("https://api.spotify.com/v1/tracks/" + trackId));
            connect(infoReply, &QNetworkReply::finished, this, [this, infoReply, user, trackId]() {
                infoReply->deleteLater();
                auto trackObj = QJsonDocument::fromJson(infoReply->readAll()).object();
                QString title = trackObj["artists"].toArray()[0].toObject()["name"].toString() +
                                " - " + trackObj["name"].toString();
                QString uri = trackObj["uri"].toString();

                QUrl qUrl("https://api.spotify.com/v1/me/player/queue");
                QUrlQuery q;
                q.addQueryItem("uri", uri);
                qUrl.setQuery(q);

                auto *addReply = nam->post(makeSpotifyRequest(qUrl.toString()), QByteArray());
                connect(addReply, &QNetworkReply::finished, this, [this, addReply, user, trackId, title]() {
                    addReply->deleteLater();
                    int status = addReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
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
        auto *qReply = nam->get(makeSpotifyRequest("https://api.spotify.com/v1/me/player/queue"));
        connect(qReply, &QNetworkReply::finished, this, [this, qReply, user, trackId, title]() {
            qReply->deleteLater();
            auto root = QJsonDocument::fromJson(qReply->readAll()).object();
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
                    nam->sendCustomRequest(makeSpotifyRequest("https://api.spotify.com/v1/me/player/next"), "POST");
                });
            }
            QTimer::singleShot((count + 1) * 250, this, [this, user]() {
                nam->sendCustomRequest(makeSpotifyRequest("https://api.spotify.com/v1/me/player/pause"), "PUT");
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
    QSslSocket::setActiveBackend(QStringLiteral("schannel"));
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

    blog(LOG_INFO, "[obs-spotify-sr] Załadowano natywny plugin Spotify Song Request.");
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
