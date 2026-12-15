#pragma once

#include <QDialog>
#include <QLineEdit>
#include <QPushButton>
#include <QCheckBox>
#include <QLabel>
#include <QVBoxLayout>
#include <QFormLayout>
#include <QGroupBox>
#include <QTabWidget>
#include <QJsonObject>

class SettingsDialog : public QDialog {
    Q_OBJECT

public:
    explicit SettingsDialog(QWidget *parent = nullptr);
    void loadFromJson(const QJsonObject &cfg);
    QJsonObject saveToJson(const QJsonObject &existingCfg) const;
    void setStatusText(const QString &status, bool isError = false);

signals:
    void startRequested();
    void stopRequested();
    void resetTokensRequested();
    void settingsSaved();

private:
    QLineEdit *editChannel;
    QLineEdit *editBotId;
    QLineEdit *editTwitchClientId;
    QLineEdit *editTwitchSecret;
    QLineEdit *editTwitchRedirect;

    QLineEdit *editSpotifyClientId;
    QLineEdit *editSpotifySecret;
    QLineEdit *editSpotifyRedirect;

    QCheckBox *chkAutoStart;
    QLabel *lblStatus;
    QPushButton *btnStart;
    QPushButton *btnStop;
    QPushButton *btnReset;
    QPushButton *btnSave;
};