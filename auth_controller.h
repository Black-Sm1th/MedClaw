#ifndef AUTH_CONTROLLER_H
#define AUTH_CONTROLLER_H

#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <functional>

class QNetworkAccessManager;

class AuthController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool loggedIn READ loggedIn NOTIFY loggedInChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString userId READ userId NOTIFY userChanged)
    Q_PROPERTY(QString phone READ phone NOTIFY userChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(QString apiBaseUrl READ apiBaseUrl NOTIFY apiBaseUrlChanged)
    Q_PROPERTY(QString apiEnvironment READ apiEnvironment NOTIFY networkEnvironmentChanged)
    Q_PROPERTY(bool enterpriseCredentialLoginEnabled READ enterpriseCredentialLoginEnabled CONSTANT)
    Q_PROPERTY(bool businessProduct READ businessProduct CONSTANT)
    Q_PROPERTY(QString tenantDisplayName READ tenantDisplayName CONSTANT)
    Q_PROPERTY(QString networkDisplayName READ networkDisplayName NOTIFY networkEnvironmentChanged)
    Q_PROPERTY(bool networkSelectionEnabled READ networkSelectionEnabled CONSTANT)
    Q_PROPERTY(bool internalApiHostInputEnabled READ internalApiHostInputEnabled NOTIFY networkEnvironmentChanged)
    Q_PROPERTY(bool internalApiHostRequired READ internalApiHostRequired NOTIFY networkEnvironmentChanged)
    Q_PROPERTY(QString internalApiHost READ internalApiHost NOTIFY internalApiHostChanged)
    Q_PROPERTY(QString creditsBalance READ creditsBalance NOTIFY creditsBalanceChanged)
    Q_PROPERTY(QVariantList creditLots READ creditLots NOTIFY creditDetailsChanged)
    Q_PROPERTY(QVariantList creditPackages READ creditPackages NOTIFY creditDetailsChanged)
    Q_PROPERTY(bool modelConfigReady READ modelConfigReady NOTIFY modelConfigReadyChanged)

public:
    explicit AuthController(QObject *parent = nullptr);

    bool loggedIn() const;
    bool busy() const;
    QString userId() const;
    QString phone() const;
    QString errorMessage() const;
    QString apiBaseUrl() const;
    QString apiEnvironment() const;
    bool enterpriseCredentialLoginEnabled() const;
    bool businessProduct() const;
    QString tenantDisplayName() const;
    QString networkDisplayName() const;
    bool networkSelectionEnabled() const;
    bool internalApiHostInputEnabled() const;
    bool internalApiHostRequired() const;
    QString internalApiHost() const;
    QString creditsBalance() const;
    QVariantList creditLots() const;
    QVariantList creditPackages() const;
    bool modelConfigReady() const;


    Q_INVOKABLE void sendSmsCode(const QString &phone);
    Q_INVOKABLE void loginWithPhone(const QString &phone, const QString &smsCode);
    Q_INVOKABLE void loginWithCredentials(const QString &username, const QString &password);
    Q_INVOKABLE bool setInternalApiHost(const QString &host);
    Q_INVOKABLE bool setNetworkEnvironment(const QString &environment);
    Q_INVOKABLE void requestWebLogin();
    Q_INVOKABLE void refreshCredits();
    Q_INVOKABLE void logout();
    Q_INVOKABLE void clearError();

signals:
    void loggedInChanged();
    void busyChanged();
    void userChanged();
    void errorMessageChanged();
    void apiBaseUrlChanged();
    void networkEnvironmentChanged();
    void internalApiHostChanged();
    void creditsBalanceChanged();
    void creditDetailsChanged();
    void modelConfigReadyChanged();
    void smsCodeSent();
    void webLoginUrlReady(const QString &url);
    void webLoginFailed(const QString &message);

private:
    void setBusy(bool busy);
    void setErrorMessage(const QString &message);
    void clearSession();
    void fetchAndApplyModelConfig(const QString &token,
                                  const std::function<void(bool, const QString &)> &done);

    QNetworkAccessManager *m_network;
    bool m_loggedIn = false;
    bool m_busy = false;
    QString m_userId;
    QString m_phone;
    QString m_accessToken;
    QString m_refreshToken;
    QString m_errorMessage;
    QString m_apiEnvironment;
    QString m_apiBaseUrl;
    QString m_internalApiHost;
    QString m_creditsBalance;
    QVariantList m_creditLots;
    QVariantList m_creditPackages;
    bool m_creditPreviewMode = false;
    bool m_modelConfigReady = false;
    bool m_creditsRefreshInFlight = false;
    bool m_webLoginRequestInFlight = false;
    quint64 m_modelConfigGeneration = 0;
    QTimer m_creditsRefreshTimer;
};

#endif // AUTH_CONTROLLER_H
