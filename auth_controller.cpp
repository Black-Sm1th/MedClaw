#include "auth_controller.h"
#include "product_config.h"

#include <QDir>
#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QSettings>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

namespace {
const char kProductionApiBaseUrl[] = "https://www.aethermind.cn/aether";
const char kTestApiBaseUrl[] = "http://111.6.178.34:23212/aether";
const char kInternalApiBaseUrl[] = "http://127.0.0.1:8002";
const char kDefaultInternalApiHost[] = "127.0.0.1";
const int kInternalApiPort = 8002;

QString normalizedBaseUrl(QString url)
{
    url = url.trimmed();
    while (url.endsWith(QLatin1Char('/')))
        url.chop(1);
    return url;
}

bool isManagedModelProvider(const QString &providerName)
{
    // These providers were created by MedClaw across product editions. Keep
    // only the provider for the active edition when applying a fresh server
    // catalog; custom providers configured by the user are left untouched.
    static const QSet<QString> managedProviders = {
        QStringLiteral("medclaw-primary"),
        QStringLiteral("government-primary"),
        QStringLiteral("imaging-primary"),
        QStringLiteral("hospital-chang2-primary"),
        QStringLiteral("qwen-vl")};
    return managedProviders.contains(providerName);
}

QString apiEnvironmentFromEnvironment(const QString &selectedEnvironment)
{
    const QString configuredEnvironment
        = qEnvironmentVariable("MEDCLAW_API_ENV").trimmed().toLower();
    if (configuredEnvironment == QStringLiteral("test"))
        return configuredEnvironment;
#ifdef MEDCLAW_NETWORK_CHOOSE
    Q_UNUSED(configuredEnvironment);
    if (selectedEnvironment == QStringLiteral("internal")
        || selectedEnvironment == QStringLiteral("prod"))
        return selectedEnvironment;
    return QStringLiteral("prod");
#else
    if (configuredEnvironment == QStringLiteral("prod")
        || configuredEnvironment == QStringLiteral("internal")) {
        const QString requiredEnvironment = ProductConfig::isInternalNetwork()
                                                ? QStringLiteral("internal")
                                                : QStringLiteral("prod");
        if (configuredEnvironment == requiredEnvironment)
            return configuredEnvironment;
        qWarning().noquote() << "[API] Ignoring MEDCLAW_API_ENV incompatible with this product:"
                             << configuredEnvironment;
        return requiredEnvironment;
    }
    const QString expectedEnvironment = ProductConfig::isInternalNetwork()
                                            ? QStringLiteral("internal")
                                            : QStringLiteral("prod");
    if (!configuredEnvironment.isEmpty() && configuredEnvironment != expectedEnvironment) {
        qWarning().noquote() << "[API] Unsupported or incompatible MEDCLAW_API_ENV value"
                             << configuredEnvironment << "; using"
                             << expectedEnvironment;
    }
    return expectedEnvironment;
#endif
}

QString apiBaseUrlForEnvironment(const QString &environment)
{
    if (environment == QStringLiteral("test"))
        return QString::fromLatin1(kTestApiBaseUrl);
    if (environment == QStringLiteral("prod"))
        return QString::fromLatin1(kProductionApiBaseUrl);
    // The internal API exposes routes directly from this root; there is no /aether prefix.
    if (environment == QStringLiteral("internal"))
        return QString::fromLatin1(kInternalApiBaseUrl);
    return QString::fromLatin1(kProductionApiBaseUrl);
}

QString tavilyBaseUrlForEnvironment(const QString &apiBaseUrl, const QString &environment)
{
    QString baseUrl = normalizedBaseUrl(apiBaseUrl);
    if (environment == QStringLiteral("prod"))
        return baseUrl + QStringLiteral("/api/tavily");

    // The test Tavily gateway is exposed at the host root, unlike the API
    // routes that are mounted below /aether. Internal deployments also use
    // their configured host directly.
    const QString aetherPath = QStringLiteral("/aether");
    if (environment == QStringLiteral("test")
        && baseUrl.endsWith(aetherPath, Qt::CaseInsensitive))
        baseUrl.chop(aetherPath.size());
    return baseUrl + QStringLiteral("/tavily");
}

QString internalApiBaseUrlForHost(const QString &host)
{
    return QStringLiteral("http://%1:%2").arg(host).arg(kInternalApiPort);
}

// Both B-end networks expose an IP box. Public and internal deployments are
// different machines, so each environment keeps its own host and switching
// networks must not overwrite the other one.
const char kPublicApiHostKey[] = "auth/publicApiHost";
const char kInternalApiHostKey[] = "auth/internalApiHost";
const int kBrokerPort = 8848;

QString normalizedApiHost(const QString &host)
{
    const QString candidate = host.trimmed();
    if (candidate.isEmpty())
        return QString();
    QHostAddress address;
    if (!address.setAddress(candidate)
        || address.protocol() != QAbstractSocket::IPv4Protocol)
        return QString();
    return address.toString();
}

QString apiHostSettingsKey(const QString &environment)
{
    return environment == QStringLiteral("internal")
               ? QString::fromLatin1(kInternalApiHostKey)
               : QString::fromLatin1(kPublicApiHostKey);
}

QString savedApiHost(QSettings &settings, const QString &environment, const QString &fallback)
{
    const QString key = apiHostSettingsKey(environment);
    if (!settings.contains(key))
        return fallback;
    // An explicitly cleared value stays empty; only a missing key falls back.
    return normalizedApiHost(settings.value(key).toString());
}

void applyImagingBrokerConfig(QJsonObject &config, const QString &host)
{
    QJsonObject plugins = config.value(QStringLiteral("plugins")).toObject();
    QJsonObject entries = plugins.value(QStringLiteral("entries")).toObject();
    // Only patch an entry the gateway already owns. Creating a bare entry here
    // would drop "enabled": true and silently disable the bundled plugin.
    if (!entries.contains(QStringLiteral("imaging-skills")))
        return;
    QJsonObject imaging = entries.value(QStringLiteral("imaging-skills")).toObject();
    QJsonObject imagingConfig = imaging.value(QStringLiteral("config")).toObject();
    if (!host.isEmpty()) {
        // RADAR and NV-Reason-CT now run as broker tools, so one broker URL
        // is enough for the whole imaging backend on this deployment.
        imagingConfig[QStringLiteral("brokerBaseUrl")]
            = QStringLiteral("http://%1:%2").arg(host).arg(kBrokerPort);
    }
    imaging[QStringLiteral("config")] = imagingConfig;
    entries[QStringLiteral("imaging-skills")] = imaging;
    plugins[QStringLiteral("entries")] = entries;
    config[QStringLiteral("plugins")] = plugins;
}

// Patch only the imaging plugin config so an IP edit takes effect without
// waiting for a fresh model list. `plugins` changes restart the gateway, which
// is the intended way to apply the new host.
bool writeImagingBrokerConfig(const QString &host, QString *errorMessage)
{
    if (!ProductConfig::isBusiness())
        return true;
    QString stateDir = qEnvironmentVariable("OPENCLAW_STATE_DIR").trimmed();
    if (stateDir.isEmpty())
        stateDir = QDir(QDir::homePath()).filePath(QStringLiteral(".openclaw"));
    const QString configPath = QDir(stateDir).filePath(QStringLiteral("openclaw.json"));
    QFile input(configPath);
    QJsonObject config;
    if (input.exists()) {
        if (!input.open(QIODevice::ReadOnly | QIODevice::Text)) {
            if (errorMessage)
                *errorMessage = QStringLiteral("无法读取 OpenClaw 配置：%1").arg(input.errorString());
            return false;
        }
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(input.readAll(), &parseError);
        input.close();
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            if (errorMessage)
                *errorMessage = QStringLiteral("OpenClaw 配置格式无效：%1")
                                    .arg(parseError.errorString());
            return false;
        }
        config = document.object();
    }
    applyImagingBrokerConfig(config, host);
    QDir().mkpath(QFileInfo(configPath).absolutePath());
    QSaveFile output(configPath);
    if (!output.open(QIODevice::WriteOnly | QIODevice::Text)
        || output.write(QJsonDocument(config).toJson(QJsonDocument::Indented)) < 0
        || !output.commit()) {
        if (errorMessage)
            *errorMessage = QStringLiteral("无法写入 OpenClaw 配置：%1").arg(output.errorString());
        return false;
    }
    return true;
}

QString apiRoutePath(const QString &route, const QString &environment)
{
    if (environment == QStringLiteral("internal")
        && route.startsWith(QStringLiteral("/api/")))
        return route.mid(4);
    return route;
}

bool isSecretJsonKey(const QString &key)
{
    const QString normalized = key.toLower();
    return normalized.contains(QStringLiteral("token"))
           || normalized.contains(QStringLiteral("ticket"))
           || normalized.contains(QStringLiteral("password"))
           || normalized == QStringLiteral("apikey")
           || normalized == QStringLiteral("api_key")
           || normalized == QStringLiteral("authorization");
}

QJsonValue redactedJsonValue(const QJsonValue &value)
{
    if (value.isObject()) {
        QJsonObject object = value.toObject();
        for (auto it = object.begin(); it != object.end(); ++it)
            it.value() = isSecretJsonKey(it.key()) ? QJsonValue(QStringLiteral("<redacted>"))
                                                   : redactedJsonValue(it.value());
        return object;
    }
    if (value.isArray()) {
        QJsonArray array = value.toArray();
        for (qsizetype i = 0; i < array.size(); ++i)
            array[i] = redactedJsonValue(array.at(i));
        return array;
    }
    return value;
}

QString bodyForLog(const QByteArray &raw)
{
    if (raw.isEmpty())
        return QStringLiteral("<empty>");
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(raw, &parseError);
    if (parseError.error != QJsonParseError::NoError)
        return QString::fromUtf8(raw);
    if (document.isObject())
        return QString::fromUtf8(QJsonDocument(redactedJsonValue(document.object()).toObject())
                                     .toJson(QJsonDocument::Compact));
    if (document.isArray())
        return QString::fromUtf8(QJsonDocument(redactedJsonValue(document.array()).toArray())
                                     .toJson(QJsonDocument::Compact));
    return QString::fromUtf8(raw);
}

void logApiRequest(const char *method,
                   const QNetworkRequest &request,
                   const QByteArray &body = QByteArray())
{
    QString parameters = bodyForLog(body);
    if (body.isEmpty()) {
        const QString query = QUrlQuery(request.url()).query(QUrl::FullyEncoded);
        parameters = query.isEmpty() ? QStringLiteral("<none>") : query;
    }
    qInfo().noquote() << "[API request]" << method << request.url().toString(QUrl::FullyEncoded)
                      << "parameters:" << parameters;
}

void logApiResponse(QNetworkReply *reply, const QByteArray &body)
{
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    qInfo().noquote() << "[API response]" << reply->url().toString(QUrl::FullyEncoded)
                      << "status:" << status << "networkError:" << reply->error()
                      << reply->errorString() << "body:" << bodyForLog(body);
}

void disableHttp2(QNetworkRequest &request)
{
    // Qt logs expected HTTP/2 401 responses as stream errors. Authentication
    // calls are infrequent, so HTTP/1.1 keeps failures quiet and deterministic.
    request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
}

QString responseMessage(const QJsonObject &body, const QString &fallback)
{
    QString message = body.value(QStringLiteral("message")).toString().trimmed();
    if (message.isEmpty())
        message = body.value(QStringLiteral("detail")).toString().trimmed();
    return message.isEmpty() ? fallback : message;
}

bool responseSucceeded(const QJsonObject &body)
{
    if (body.value(QStringLiteral("ok")).toBool(false))
        return true;
    const QJsonValue code = body.value(QStringLiteral("code"));
    return (code.isDouble() && code.toInt() == 200)
           || (code.isString() && code.toString() == QStringLiteral("200"));
}

QString userIdFromLoginData(const QJsonObject &data, const QString &phone)
{
    QString userId = data.value(QStringLiteral("userId")).toVariant().toString().trimmed();
    if (userId.isEmpty())
        userId = data.value(QStringLiteral("user_id")).toVariant().toString().trimmed();
    if (userId.isEmpty())
        userId = data.value(QStringLiteral("id")).toVariant().toString().trimmed();
    const QJsonObject user = data.value(QStringLiteral("user")).toObject();
    if (userId.isEmpty() && !user.isEmpty())
        userId = user.value(QStringLiteral("id")).toVariant().toString().trimmed();
    if (userId.isEmpty())
        userId = data.value(QStringLiteral("userInfo"))
                     .toObject()
                     .value(QStringLiteral("id"))
                     .toVariant()
                     .toString()
                     .trimmed();
    return userId.isEmpty() ? QStringLiteral("phone:%1").arg(phone) : userId;
}

bool writeOpenClawModelConfig(const QJsonArray &sourceModels,
                              const QString &stableToken,
                              const QString &apiBaseUrl,
                              const QString &apiEnvironment,
                              const QString &deploymentHost,
                              QString *errorMessage)
{
    QJsonArray models;
    QString firstModelId;
    QString firstImageModelId;
    QSet<QString> seenIds;
    for (const QJsonValue &value : sourceModels) {
        if (!value.isObject())
            continue;
        QJsonObject model = value.toObject();
        // Pricing metadata is returned by the account API for client-side
        // display, but the installed Gateway config schema rejects it.
        model.remove(QStringLiteral("pricing"));
        const QString id = model.value(QStringLiteral("id")).toString().trimmed();
        if (id.isEmpty() || seenIds.contains(id))
            continue;
        seenIds.insert(id);
        if (model.value(QStringLiteral("name")).toString().trimmed().isEmpty())
            model[QStringLiteral("name")] = id;
        models.append(model);
        if (firstModelId.isEmpty())
            firstModelId = id;
        const QJsonArray inputs = model.value(QStringLiteral("input")).toArray();
        for (const QJsonValue &input : inputs) {
            if (input.toString() == QLatin1String("image")) {
                firstImageModelId = id;
                break;
            }
        }
    }
    if (models.isEmpty()) {
        if (errorMessage)
            *errorMessage = QStringLiteral("模型列表为空");
        return false;
    }

    QString stateDir = qEnvironmentVariable("OPENCLAW_STATE_DIR").trimmed();
    if (stateDir.isEmpty())
        stateDir = QDir(QDir::homePath()).filePath(QStringLiteral(".openclaw"));
    const QString configPath = QDir(stateDir).filePath(QStringLiteral("openclaw.json"));
    QFile input(configPath);
    QJsonObject config;
    if (input.exists()) {
        if (!input.open(QIODevice::ReadOnly | QIODevice::Text)) {
            if (errorMessage)
                *errorMessage = QStringLiteral("无法读取 OpenClaw 配置：%1").arg(input.errorString());
            return false;
        }
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(input.readAll(), &parseError);
        input.close();
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            if (errorMessage)
                *errorMessage = QStringLiteral("OpenClaw 配置格式无效：%1")
                                    .arg(parseError.errorString());
            return false;
        }
        config = document.object();
    }

    QJsonObject modelsConfig = config.value(QStringLiteral("models")).toObject();
    QJsonObject providers = modelsConfig.value(QStringLiteral("providers")).toObject();
    QJsonObject provider;
    const QString managedProviderName = ProductConfig::isBusiness()
                                            ? QStringLiteral("%1-primary").arg(
                                                  ProductConfig::tenantKey())
                                            : QStringLiteral("medclaw-primary");
    QString providerBaseUrl = normalizedBaseUrl(apiBaseUrl);
    if (!providerBaseUrl.endsWith(QStringLiteral("/v1")))
        providerBaseUrl += QStringLiteral("/v1");
    provider[QStringLiteral("baseUrl")] = providerBaseUrl;
    provider[QStringLiteral("apiKey")] = stableToken;
    provider[QStringLiteral("api")] = QStringLiteral("openai-completions");
    provider[QStringLiteral("models")] = models;
    QStringList staleManagedProviders;
    for (auto it = providers.constBegin(); it != providers.constEnd(); ++it) {
        if (it.key() != managedProviderName && isManagedModelProvider(it.key()))
            staleManagedProviders.append(it.key());
    }
    for (const QString &providerName : staleManagedProviders)
        providers.remove(providerName);
    providers[managedProviderName] = provider;
    modelsConfig[QStringLiteral("mode")] = QStringLiteral("merge");
    modelsConfig[QStringLiteral("providers")] = providers;
    config[QStringLiteral("models")] = modelsConfig;

    // Update plugin credentials and endpoints alongside the model provider.
    // Keep plugin enablement, KB dataDir, OCR settings, and other values intact.
    QJsonObject plugins = config.value(QStringLiteral("plugins")).toObject();
    QJsonObject entries = plugins.value(QStringLiteral("entries")).toObject();
    if (entries.contains(QStringLiteral("tavily"))) {
        QJsonObject tavily = entries.value(QStringLiteral("tavily")).toObject();
        QJsonObject tavilyConfig = tavily.value(QStringLiteral("config")).toObject();
        QJsonObject webSearch = tavilyConfig.value(QStringLiteral("webSearch")).toObject();
        webSearch[QStringLiteral("baseUrl")]
            = tavilyBaseUrlForEnvironment(apiBaseUrl, apiEnvironment);
        webSearch[QStringLiteral("apiKey")] = stableToken;
        tavilyConfig[QStringLiteral("webSearch")] = webSearch;
        tavily[QStringLiteral("config")] = tavilyConfig;
        entries[QStringLiteral("tavily")] = tavily;
    }
    if (entries.contains(QStringLiteral("kb"))) {
        QJsonObject kb = entries.value(QStringLiteral("kb")).toObject();
        QJsonObject kbConfig = kb.value(QStringLiteral("config")).toObject();
        QJsonObject embedding = kbConfig.value(QStringLiteral("embedding")).toObject();
        embedding[QStringLiteral("apiKey")] = stableToken;
        embedding[QStringLiteral("baseUrl")] = providerBaseUrl;
        embedding[QStringLiteral("dimensions")] = 1024;
        embedding[QStringLiteral("model")] = QStringLiteral("bge-m3");
        kbConfig[QStringLiteral("embedding")] = embedding;
        kb[QStringLiteral("config")] = kbConfig;
        entries[QStringLiteral("kb")] = kb;
    }
    if (plugins.contains(QStringLiteral("entries"))) {
        plugins[QStringLiteral("entries")] = entries;
        config[QStringLiteral("plugins")] = plugins;
    }

    QJsonObject agents = config.value(QStringLiteral("agents")).toObject();
    QJsonObject defaults = agents.value(QStringLiteral("defaults")).toObject();
    const QString primaryRef = QStringLiteral("%1/%2").arg(managedProviderName, firstModelId);
    QJsonObject defaultModel = defaults.value(QStringLiteral("model")).toObject();
    defaultModel[QStringLiteral("primary")] = primaryRef;
    defaults[QStringLiteral("model")] = defaultModel;
    QJsonObject defaultModels = defaults.value(QStringLiteral("models")).toObject();
    QStringList staleManagedRefs;
    for (auto it = defaultModels.constBegin(); it != defaultModels.constEnd(); ++it) {
        const QString providerName = it.key().section(QLatin1Char('/'), 0, 0);
        if (isManagedModelProvider(providerName))
            staleManagedRefs.append(it.key());
    }
    for (const QString &key : staleManagedRefs)
        defaultModels.remove(key);
    for (const QJsonValue &value : models) {
        const QString id = value.toObject().value(QStringLiteral("id")).toString();
        defaultModels[QStringLiteral("%1/%2").arg(managedProviderName, id)] = QJsonObject();
    }
    defaults[QStringLiteral("models")] = defaultModels;
    if (!firstImageModelId.isEmpty()) {
        QJsonObject imageModel = defaults.value(QStringLiteral("imageModel")).toObject();
        imageModel[QStringLiteral("primary")]
            = QStringLiteral("%1/%2").arg(managedProviderName, firstImageModelId);
        defaults[QStringLiteral("imageModel")] = imageModel;
    } else {
        defaults.remove(QStringLiteral("imageModel"));
    }
    agents[QStringLiteral("defaults")] = defaults;
    config[QStringLiteral("agents")] = agents;
    // Every B-end build points the imaging backend at the IP the user entered.
    // RADAR and NV-Reason-CT are broker tools now, so only brokerBaseUrl is
    // needed; both networks use the same port on their own deployment host.
    applyImagingBrokerConfig(config, deploymentHost);

    QDir().mkpath(QFileInfo(configPath).absolutePath());
    QSaveFile output(configPath);
    if (!output.open(QIODevice::WriteOnly | QIODevice::Text)
        || output.write(QJsonDocument(config).toJson(QJsonDocument::Indented)) < 0
        || !output.commit()) {
        if (errorMessage)
            *errorMessage = QStringLiteral("无法写入 OpenClaw 配置：%1").arg(output.errorString());
        return false;
    }
    return true;
}
} // namespace

AuthController::AuthController(QObject *parent)
    : QObject(parent)
    , m_network(new QNetworkAccessManager(this))
{
    m_creditsRefreshTimer.setInterval(15000);
    connect(&m_creditsRefreshTimer, &QTimer::timeout, this, &AuthController::refreshCredits);
    QSettings settings;
    // Keep account sessions partitioned by product, tenant, and network.
    if (ProductConfig::isBusiness()
        && !settings.value(QStringLiteral("auth/productSettingsMigrationComplete"), false)
                .toBool()) {
        QSettings *legacyProductSettings = nullptr;
#if defined(MEDCLAW_TENANT_GOVERNMENT) && defined(MEDCLAW_NETWORK_PUBLIC)
        QSettings legacy(QStringLiteral("AetherMED"),
                         QStringLiteral("Aether study Government"));
        legacyProductSettings = &legacy;
#elif defined(MEDCLAW_TENANT_HOSPITAL_CHANG2) && defined(MEDCLAW_NETWORK_INTERNAL)
        QSettings legacy(QStringLiteral("AetherMED hospital-chang2"),
                         QStringLiteral("Aether study"));
        legacyProductSettings = &legacy;
#endif
        if (legacyProductSettings
            && settings.value(QStringLiteral("auth/accessToken")).toString().isEmpty()) {
            const QStringList credentialKeys = {QStringLiteral("auth/accessToken"),
                                                QStringLiteral("auth/refreshToken"),
                                                QStringLiteral("auth/userId"),
                                                QStringLiteral("auth/phone"),
                                                QStringLiteral("auth/creditsBalance"),
                                                QStringLiteral("auth/internalApiHost")};
            for (const QString &key : credentialKeys) {
                if (!settings.contains(key))
                    settings.setValue(key, legacyProductSettings->value(key));
            }
        }
        settings.setValue(QStringLiteral("auth/productSettingsMigrationComplete"), true);
        settings.sync();
    }
    // Import credentials from an earlier product name once. Without the marker,
    // a later logout could be undone by importing the stale token on next launch.
    const QString migrationKey = QStringLiteral("auth/legacyMigrationCompleted");
#ifdef MEDCLAW_PRODUCT_B
    // B accounts must never inherit the C product's saved login session.
    const bool allowLegacyCredentialMigration = false;
#else
    const bool allowLegacyCredentialMigration = true;
#endif
    if (allowLegacyCredentialMigration && !settings.value(migrationKey, false).toBool()
        && settings.value(QStringLiteral("auth/accessToken")).toString().isEmpty()) {
        const QStringList legacyApplicationNames = {QStringLiteral("Aether_ClawDESK"),
                                                    QStringLiteral("ClawDESK")};
        for (const QString &applicationName : legacyApplicationNames) {
            QSettings legacySettings(QStringLiteral("AetherMED"), applicationName);
            const QString legacyToken = legacySettings.value(QStringLiteral("auth/accessToken"))
                                            .toString();
            const QString legacyPhone
                = legacySettings.value(QStringLiteral("auth/phone")).toString().trimmed();
            QString legacyUserId
                = legacySettings.value(QStringLiteral("auth/userId")).toString().trimmed();
            if (legacyUserId.isEmpty() && !legacyPhone.isEmpty())
                legacyUserId = QStringLiteral("phone:%1").arg(legacyPhone);
            if (!legacyToken.isEmpty() && !legacyUserId.isEmpty()) {
                settings.setValue(QStringLiteral("auth/accessToken"), legacyToken);
                settings.setValue(QStringLiteral("auth/refreshToken"),
                                  legacySettings.value(QStringLiteral("auth/refreshToken")));
                settings.setValue(QStringLiteral("auth/userId"), legacyUserId);
                settings.setValue(QStringLiteral("auth/phone"), legacyPhone);
                break;
            }
        }
    }
    if (!settings.value(migrationKey, false).toBool()) {
        settings.setValue(migrationKey, true);
        settings.sync();
    }
    const QString savedNetworkEnvironment
        = settings.value(QStringLiteral("auth/networkEnvironment")).toString().trimmed().toLower();
    m_apiEnvironment = apiEnvironmentFromEnvironment(savedNetworkEnvironment);
    m_apiBaseUrl = normalizedBaseUrl(apiBaseUrlForEnvironment(m_apiEnvironment));
    if (ProductConfig::isBusiness()) {
        // Migration: the first public B build stored its imaging host in the
        // shared auth/internalApiHost key. Only a public-only build can safely
        // copy it — in a selectable build that key belongs to the internal box.
        if (!ProductConfig::isInternalNetwork() && !ProductConfig::isNetworkSelectable()
            && !settings.contains(QString::fromLatin1(kPublicApiHostKey))) {
            const QString legacyHost = normalizedApiHost(
                settings.value(QString::fromLatin1(kInternalApiHostKey)).toString());
            if (!legacyHost.isEmpty()) {
                settings.setValue(QString::fromLatin1(kPublicApiHostKey), legacyHost);
                settings.sync();
            }
        }
        // Public and internal deployments have their own IP; load only the
        // current environment's host so editing one never touches the other.
        m_internalApiHost = savedApiHost(
            settings,
            m_apiEnvironment,
            m_apiEnvironment == QStringLiteral("internal")
                ? QString::fromLatin1(kDefaultInternalApiHost)
                : QString());
        if (m_apiEnvironment == QStringLiteral("internal"))
            m_apiBaseUrl = m_internalApiHost.isEmpty()
                               ? QString() : internalApiBaseUrlForHost(m_internalApiHost);
    }
    settings.remove(QStringLiteral("auth/apiBaseUrl"));
    qInfo().noquote() << "[API] environment:" << m_apiEnvironment
                      << "baseUrl:" << m_apiBaseUrl;
    m_accessToken = settings.value(QStringLiteral("auth/accessToken")).toString();
    m_refreshToken = settings.value(QStringLiteral("auth/refreshToken")).toString();
    m_userId = settings.value(QStringLiteral("auth/userId")).toString().trimmed();
    m_phone = settings.value(QStringLiteral("auth/phone")).toString();
    m_creditsBalance = settings.value(QStringLiteral("auth/creditsBalance")).toString();

    const QString previewPath = qEnvironmentVariable("MEDCLAW_ACCOUNT_PREVIEW_FILE").trimmed();
    if (!previewPath.isEmpty()) {
        QFile previewFile(previewPath);
        if (previewFile.open(QIODevice::ReadOnly)) {
            const QJsonDocument previewDocument = QJsonDocument::fromJson(previewFile.readAll());
            const QJsonObject previewRoot = previewDocument.object();
            const QJsonObject previewData = previewRoot.value(QStringLiteral("data")).toObject();
            const QJsonObject credits = previewData.isEmpty() ? previewRoot : previewData;
            if (!credits.isEmpty()) {
                const QJsonObject wallet = credits.value(QStringLiteral("wallet")).toObject();
                m_creditsBalance = wallet.value(QStringLiteral("available_balance"))
                                       .toVariant()
                                       .toString()
                                       .trimmed();
                if (m_creditsBalance.isEmpty())
                    m_creditsBalance
                        = wallet.value(QStringLiteral("balance")).toVariant().toString().trimmed();
                m_creditLots = credits.value(QStringLiteral("credit_lots")).toArray().toVariantList();
                m_creditPackages
                    = credits.value(QStringLiteral("packages")).toArray().toVariantList();
                m_userId = QStringLiteral("account-preview");
                m_phone = credits.value(QStringLiteral("preview_phone"))
                              .toString(QStringLiteral("13812348888"));
                m_accessToken.clear();
                m_refreshToken.clear();
                m_loggedIn = true;
                m_modelConfigReady = true;
                m_creditPreviewMode = true;
                return;
            }
        }
        qWarning() << "Unable to load account preview data:" << previewPath;
    }

    m_loggedIn = !m_accessToken.isEmpty() && !m_userId.isEmpty();
    if (m_loggedIn) {
        QTimer::singleShot(0, this, [this]() {
            fetchAndApplyModelConfig(m_accessToken, [this](bool ok, const QString &message) {
                if (!ok) {
                    setErrorMessage(message);
                    const bool wasLoggedIn = m_loggedIn;
                    m_loggedIn = false;
                    if (wasLoggedIn)
                        emit loggedInChanged();
                } else {
                    refreshCredits();
                    m_creditsRefreshTimer.start();
                }
            });
        });
    }
}

bool AuthController::loggedIn() const
{
    return m_loggedIn;
}
bool AuthController::busy() const
{
    return m_busy;
}
QString AuthController::userId() const
{
    return m_userId;
}
QString AuthController::phone() const
{
    return m_phone;
}
QString AuthController::errorMessage() const
{
    return m_errorMessage;
}
QString AuthController::apiBaseUrl() const
{
    return m_apiBaseUrl;
}

QString AuthController::apiEnvironment() const
{
    return m_apiEnvironment;
}
bool AuthController::enterpriseCredentialLoginEnabled() const
{
    return ProductConfig::isBusiness();
}

bool AuthController::businessProduct() const
{
    return ProductConfig::isBusiness();
}

QString AuthController::tenantDisplayName() const
{
    return ProductConfig::tenantDisplayName();
}

QString AuthController::networkDisplayName() const
{
    return m_apiEnvironment == QStringLiteral("internal") ? QStringLiteral("内网")
                                                               : QStringLiteral("公网");
}

bool AuthController::networkSelectionEnabled() const
{
    return ProductConfig::isBusiness() && ProductConfig::isNetworkSelectable();
}

bool AuthController::internalApiHostInputEnabled() const
{
    return ProductConfig::isBusiness();
}

bool AuthController::internalApiHostRequired() const
{
    return ProductConfig::isBusiness() && m_apiEnvironment == QStringLiteral("internal");
}

QString AuthController::internalApiHost() const
{
    return m_internalApiHost;
}

bool AuthController::setInternalApiHost(const QString &host)
{
    if (!internalApiHostInputEnabled())
        return false;

    const QString candidate = host.trimmed();
    if (candidate.isEmpty() && internalApiHostRequired()) {
        setErrorMessage(QStringLiteral("请输入有效的内网IPv4地址"));
        return false;
    }

    const QString normalizedHost = normalizedApiHost(candidate);
    if (!candidate.isEmpty() && normalizedHost.isEmpty()) {
        setErrorMessage(QStringLiteral("请输入有效的内网IPv4地址"));
        return false;
    }

    QSettings settings;
    settings.setValue(apiHostSettingsKey(m_apiEnvironment), normalizedHost);
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        setErrorMessage(QStringLiteral("无法保存IP地址设置"));
        return false;
    }

    const bool hostChanged = m_internalApiHost != normalizedHost;
    // In public mode this value only feeds the imaging broker config; the
    // public service API stays on its domain.
    const QString newBaseUrl = m_apiEnvironment == QStringLiteral("internal")
                                   ? internalApiBaseUrlForHost(normalizedHost)
                                   : m_apiBaseUrl;
    const bool baseUrlChanged = m_apiBaseUrl != newBaseUrl;
    m_internalApiHost = normalizedHost;
    m_apiBaseUrl = newBaseUrl;
    if (hostChanged)
        emit internalApiHostChanged();
    if (baseUrlChanged)
        emit apiBaseUrlChanged();
    if (hostChanged || baseUrlChanged) {
        QString configError;
        if (!writeImagingBrokerConfig(m_internalApiHost, &configError))
            qWarning().noquote() << "[API] imaging broker config not saved:" << configError;
    }
    clearError();
    qInfo().noquote() << "[API] deployment host updated to" << m_internalApiHost;
    return true;
}

bool AuthController::setNetworkEnvironment(const QString &environment)
{
    if (!networkSelectionEnabled() || m_busy)
        return false;
    const QString normalized = environment.trimmed().toLower();
    if (normalized != QStringLiteral("prod")
        && normalized != QStringLiteral("internal"))
        return false;

    QSettings settings;
    // Persist the host of the network we are leaving before switching keys.
    settings.setValue(apiHostSettingsKey(m_apiEnvironment), m_internalApiHost);
    settings.setValue(QStringLiteral("auth/networkEnvironment"), normalized);
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        setErrorMessage(QStringLiteral("无法保存网络环境设置"));
        return false;
    }

    const QString previousEnvironment = m_apiEnvironment;
    const QString previousBaseUrl = m_apiBaseUrl;
    const QString previousInternalHost = m_internalApiHost;
    m_apiEnvironment = normalized;
    if (normalized == QStringLiteral("internal")) {
        m_internalApiHost = savedApiHost(
            settings,
            m_apiEnvironment,
            QString::fromLatin1(kDefaultInternalApiHost));
        m_apiBaseUrl = m_internalApiHost.isEmpty()
                           ? QString() : internalApiBaseUrlForHost(m_internalApiHost);
    } else {
        // The public service API keeps its domain; the host box only drives
        // the imaging broker for this deployment.
        m_internalApiHost = savedApiHost(settings, m_apiEnvironment, QString());
        m_apiBaseUrl = normalizedBaseUrl(apiBaseUrlForEnvironment(normalized));
    }
    if (previousEnvironment != m_apiEnvironment)
        emit networkEnvironmentChanged();
    if (previousInternalHost != m_internalApiHost)
        emit internalApiHostChanged();
    if (previousBaseUrl != m_apiBaseUrl)
        emit apiBaseUrlChanged();
    if (previousEnvironment != m_apiEnvironment && m_loggedIn)
        clearSession();
    if (previousInternalHost != m_internalApiHost) {
        QString configError;
        if (!writeImagingBrokerConfig(m_internalApiHost, &configError))
            qWarning().noquote() << "[API] imaging broker config not saved:" << configError;
    }
    clearError();
    qInfo().noquote() << "[API] selected environment:" << m_apiEnvironment
                      << "baseUrl:" << m_apiBaseUrl
                      << "deploymentHost:" << m_internalApiHost;
    return true;
}
QString AuthController::creditsBalance() const
{
    return m_creditsBalance;
}
QVariantList AuthController::creditLots() const
{
    return m_creditLots;
}
QVariantList AuthController::creditPackages() const
{
    return m_creditPackages;
}
bool AuthController::modelConfigReady() const
{
    return m_modelConfigReady;
}

void AuthController::setBusy(bool busy)
{
    if (m_busy == busy)
        return;
    m_busy = busy;
    emit busyChanged();
}

void AuthController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message)
        return;
    m_errorMessage = message;
    emit errorMessageChanged();
}

void AuthController::clearError()
{
    setErrorMessage(QString());
}

void AuthController::fetchAndApplyModelConfig(const QString &token,
                                              const std::function<void(bool, const QString &)> &done)
{
    const quint64 generation = ++m_modelConfigGeneration;
    qInfo().noquote() << "[KB-INIT][Auth] requesting model configuration"
                      << "generation=" << generation
                      << "hasToken=" << !token.isEmpty()
                      << "apiHost=" << QUrl(m_apiBaseUrl).host();
    if (m_modelConfigReady) {
        m_modelConfigReady = false;
        emit modelConfigReadyChanged();
    }
    QNetworkRequest request(QUrl(m_apiBaseUrl + QStringLiteral("/v1/model-configs")));
    disableHttp2(request);
    request.setRawHeader("Authorization", QByteArray("Bearer ") + token.toUtf8());
    logApiRequest("GET", request);
    QNetworkReply *reply = m_network->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, token, generation, done]() {
        const QByteArray raw = reply->readAll();
        logApiResponse(reply, raw);
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(raw, &parseError);
        const bool current = generation == m_modelConfigGeneration && token == m_accessToken;
        QJsonArray modelArray;
        if (document.isArray())
            modelArray = document.array();
        else if (document.isObject())
            modelArray = document.object().value(QStringLiteral("models")).toArray();
        bool ok = reply->error() == QNetworkReply::NoError && !modelArray.isEmpty();
        QString message;
        qInfo().noquote() << "[KB-INIT][Auth] model configuration response"
                          << "generation=" << generation
                          << "current=" << current
                          << "httpStatus=" << status
                          << "networkError=" << reply->error()
                          << "modelCount=" << modelArray.size()
                          << "jsonError=" << parseError.errorString();
        if (!ok) {
            QJsonObject body = document.isObject() ? document.object() : QJsonObject();
            message = status == 401 ? QStringLiteral("登录已失效，请重新登录")
                                    : responseMessage(body,
                                                      reply->errorString().isEmpty()
                                                          ? QStringLiteral("模型列表获取失败")
                                                          : reply->errorString());
        } else {
            if (current) {
                ok = writeOpenClawModelConfig(
                    modelArray, token, m_apiBaseUrl, m_apiEnvironment, m_internalApiHost, &message);
                qInfo().noquote() << "[KB-INIT][Auth] model configuration applied"
                                  << "generation=" << generation
                                  << "success=" << ok
                                  << "message=" << message;
            }
            if (ok && current && !m_modelConfigReady) {
                m_modelConfigReady = true;
                qInfo() << "[KB-INIT][Auth] model configuration ready";
                emit modelConfigReadyChanged();
            }
        }
        if (current) {
            qInfo().noquote() << "[KB-INIT][Auth] model configuration callback"
                              << "success=" << ok
                              << "message=" << message;
            done(ok, message);
            if (status == 401)
                clearSession();
        }
        reply->deleteLater();
    });
}

void AuthController::sendSmsCode(const QString &phone)
{
    if (ProductConfig::isBusiness()) {
        setErrorMessage(QStringLiteral("B端请使用账号密码登录"));
        return;
    }
    const QString normalizedPhone = phone.trimmed();
    if (!QRegularExpression(QStringLiteral("^1[3-9]\\d{9}$")).match(normalizedPhone).hasMatch()) {
        setErrorMessage(QStringLiteral("请输入正确的 11 位手机号"));
        return;
    }

    setBusy(true);
    clearError();
    QNetworkRequest request(QUrl(m_apiBaseUrl
                                 + apiRoutePath(QStringLiteral("/api/auth/sms/send"),
                                                m_apiEnvironment)));
    disableHttp2(request);
    request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    QJsonObject payload;
    payload.insert(QStringLiteral("phone"), normalizedPhone);
    const QByteArray requestBody = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    logApiRequest("POST", request, requestBody);
    QNetworkReply *reply = m_network->post(request, requestBody);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        setBusy(false);
        const QByteArray raw = reply->readAll();
        logApiResponse(reply, raw);
        const QJsonObject body = QJsonDocument::fromJson(raw).object();
        const bool ok = reply->error() == QNetworkReply::NoError && responseSucceeded(body);
        if (ok)
            emit smsCodeSent();
        else
            setErrorMessage(responseMessage(body,
                                            reply->errorString().isEmpty()
                                                ? QStringLiteral("验证码发送失败")
                                                : reply->errorString()));
        reply->deleteLater();
    });
}

void AuthController::loginWithPhone(const QString &phone, const QString &smsCode)
{
    if (ProductConfig::isBusiness()) {
        setErrorMessage(QStringLiteral("B端请使用账号密码登录"));
        return;
    }
    const QString normalizedPhone = phone.trimmed();
    const QString normalizedCode = smsCode.trimmed();
    if (!QRegularExpression(QStringLiteral("^1[3-9]\\d{9}$")).match(normalizedPhone).hasMatch()) {
        setErrorMessage(QStringLiteral("请输入正确的 11 位手机号"));
        return;
    }
    if (normalizedCode.isEmpty()) {
        setErrorMessage(QStringLiteral("请输入短信验证码"));
        return;
    }

    setBusy(true);
    clearError();
    QNetworkRequest request(QUrl(m_apiBaseUrl
                                 + apiRoutePath(QStringLiteral("/api/auth/sms/agent-login"),
                                                m_apiEnvironment)));
    disableHttp2(request);
    request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    QJsonObject payload;
    payload.insert(QStringLiteral("phone"), normalizedPhone);
    payload.insert(QStringLiteral("code"), normalizedCode);
    const QByteArray requestBody = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    logApiRequest("POST", request, requestBody);
    QNetworkReply *reply = m_network->post(request, requestBody);
    connect(reply, &QNetworkReply::finished, this, [this, reply, normalizedPhone]() {
        const QByteArray raw = reply->readAll();
        logApiResponse(reply, raw);
        const QJsonObject body = QJsonDocument::fromJson(raw).object();
        QJsonObject data = body.value(QStringLiteral("data")).toObject();
        if (data.isEmpty())
            data = body;
        QString accessToken = data.value(QStringLiteral("stable_token")).toString().trimmed();
        if (accessToken.isEmpty())
            accessToken = data.value(QStringLiteral("accessToken")).toString().trimmed();
        const bool ok = reply->error() == QNetworkReply::NoError && accessToken.size() > 0;
        if (!ok) {
            setBusy(false);
            setErrorMessage(responseMessage(body,
                                            reply->errorString().isEmpty()
                                                ? QStringLiteral("登录失败，请检查验证码")
                                                : reply->errorString()));
            reply->deleteLater();
            return;
        }

        m_accessToken = accessToken;
        m_refreshToken = data.value(QStringLiteral("refreshToken")).toString();
        m_phone = data.value(QStringLiteral("phone")).toString();
        if (m_phone.isEmpty())
            m_phone = normalizedPhone;
        m_userId = userIdFromLoginData(data, m_phone);
        const QString credits = data.value(QStringLiteral("credits_balance")).toString();
        if (m_creditsBalance != credits) {
            m_creditsBalance = credits;
            emit creditsBalanceChanged();
        }
        QSettings settings;
        settings.setValue(QStringLiteral("auth/accessToken"), m_accessToken);
        settings.setValue(QStringLiteral("auth/refreshToken"), m_refreshToken);
        settings.setValue(QStringLiteral("auth/userId"), m_userId);
        settings.setValue(QStringLiteral("auth/phone"), m_phone);
        settings.setValue(QStringLiteral("auth/creditsBalance"), m_creditsBalance);
        m_modelConfigReady = false;
        emit modelConfigReadyChanged();
        fetchAndApplyModelConfig(m_accessToken, [this](bool configOk, const QString &message) {
            setBusy(false);
            if (!configOk) {
                setErrorMessage(message);
                const bool wasLoggedIn = m_loggedIn;
                m_loggedIn = false;
                if (wasLoggedIn)
                    emit loggedInChanged();
                return;
            }
            refreshCredits();
            m_creditsRefreshTimer.start();
            const bool wasLoggedIn = m_loggedIn;
            m_loggedIn = true;
            emit userChanged();
            if (!wasLoggedIn)
                emit loggedInChanged();
        });
        reply->deleteLater();
    });
}

void AuthController::loginWithCredentials(const QString &username, const QString &password)
{
    if (!ProductConfig::isBusiness()) {
        setErrorMessage(QStringLiteral("C端请使用手机号验证码登录"));
        return;
    }
    const QString normalizedUsername = username.trimmed();
    if (normalizedUsername.isEmpty()) {
        setErrorMessage(QStringLiteral("请输入账号"));
        return;
    }
    if (password.isEmpty()) {
        setErrorMessage(QStringLiteral("请输入密码"));
        return;
    }
    if (internalApiHostRequired() && m_internalApiHost.isEmpty()) {
        setErrorMessage(QStringLiteral("请输入有效的内网IPv4地址"));
        return;
    }

    setBusy(true);
    clearError();
    QNetworkRequest request(
        QUrl(m_apiBaseUrl
             + apiRoutePath(QStringLiteral("/api/enterprise/auth/agent-login"),
                            m_apiEnvironment)));
    disableHttp2(request);
    request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    QJsonObject payload;
    payload.insert(QStringLiteral("username"), normalizedUsername);
    payload.insert(QStringLiteral("password"), password);
    payload.insert(QStringLiteral("enterprise_code"), ProductConfig::tenantCode());
    const QByteArray requestBody = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    logApiRequest("POST", request, requestBody);
    QNetworkReply *reply = m_network->post(request, requestBody);
    connect(reply, &QNetworkReply::finished, this, [this, reply, normalizedUsername]() {
        const QByteArray raw = reply->readAll();
        logApiResponse(reply, raw);
        const QJsonDocument document = QJsonDocument::fromJson(raw);
        const QJsonObject body = document.isObject() ? document.object() : QJsonObject();
        QString accessToken = body.value(QStringLiteral("stable_token")).toString().trimmed();
        if (accessToken.isEmpty())
            accessToken = body.value(QStringLiteral("access_token")).toString().trimmed();
        if (accessToken.isEmpty())
            accessToken = body.value(QStringLiteral("accessToken")).toString().trimmed();
        const bool ok = reply->error() == QNetworkReply::NoError && !accessToken.isEmpty();
        if (!ok) {
            setBusy(false);
            setErrorMessage(responseMessage(body,
                                            reply->errorString().isEmpty()
                                                ? QStringLiteral("登录失败，请检查账号和密码")
                                                : reply->errorString()));
            reply->deleteLater();
            return;
        }

        m_accessToken = accessToken;
        m_refreshToken = body.value(QStringLiteral("refresh_token")).toString();
        if (m_refreshToken.isEmpty())
            m_refreshToken = body.value(QStringLiteral("refreshToken")).toString();
        m_phone = body.value(QStringLiteral("username")).toString().trimmed();
        if (m_phone.isEmpty())
            m_phone = normalizedUsername;
        m_userId = userIdFromLoginData(body, m_phone);
        const QString credits = body.value(QStringLiteral("credits_balance")).toString();
        if (m_creditsBalance != credits) {
            m_creditsBalance = credits;
            emit creditsBalanceChanged();
        }
        QSettings settings;
        settings.setValue(QStringLiteral("auth/accessToken"), m_accessToken);
        settings.setValue(QStringLiteral("auth/refreshToken"), m_refreshToken);
        settings.setValue(QStringLiteral("auth/userId"), m_userId);
        settings.setValue(QStringLiteral("auth/phone"), m_phone);
        settings.setValue(QStringLiteral("auth/creditsBalance"), m_creditsBalance);
        m_modelConfigReady = false;
        emit modelConfigReadyChanged();
        fetchAndApplyModelConfig(m_accessToken, [this](bool configOk, const QString &message) {
            setBusy(false);
            if (!configOk) {
                setErrorMessage(message);
                const bool wasLoggedIn = m_loggedIn;
                m_loggedIn = false;
                if (wasLoggedIn)
                    emit loggedInChanged();
                return;
            }
            refreshCredits();
            m_creditsRefreshTimer.start();
            const bool wasLoggedIn = m_loggedIn;
            m_loggedIn = true;
            emit userChanged();
            if (!wasLoggedIn)
                emit loggedInChanged();
        });
        reply->deleteLater();
    });
}

void AuthController::requestWebLogin()
{
    if (m_webLoginRequestInFlight)
        return;
    if (!m_loggedIn || m_accessToken.isEmpty()) {
        emit webLoginFailed(QStringLiteral("当前登录状态无效，请重新登录"));
        return;
    }

    m_webLoginRequestInFlight = true;
    const QString token = m_accessToken;
    QNetworkRequest request(QUrl(m_apiBaseUrl
                                 + apiRoutePath(QStringLiteral("/api/auth/web-login-ticket"),
                                                m_apiEnvironment)));
    disableHttp2(request);
    request.setRawHeader("Authorization", QByteArray("Bearer ") + token.toUtf8());
    request.setRawHeader("Accept", "application/json");
    logApiRequest("POST", request);
    QNetworkReply *reply = m_network->post(request, QByteArray());
    connect(reply, &QNetworkReply::finished, this, [this, reply, token]() {
        m_webLoginRequestInFlight = false;
        const QByteArray raw = reply->readAll();
        logApiResponse(reply, raw);

        if (token != m_accessToken) {
            reply->deleteLater();
            return;
        }

        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(raw, &parseError);
        const QJsonObject body = document.isObject() ? document.object() : QJsonObject();
        const QJsonObject wrappedData = body.value(QStringLiteral("data")).toObject();
        const QJsonObject data = wrappedData.isEmpty() ? body : wrappedData;
        const QString ticket = data.value(QStringLiteral("ticket")).toString().trimmed();
        if (reply->error() != QNetworkReply::NoError || ticket.isEmpty()) {
            const QString fallback = reply->errorString().isEmpty()
                                         ? QStringLiteral("官网登录凭证获取失败，请稍后重试")
                                         : reply->errorString();
            emit webLoginFailed(responseMessage(body, fallback));
            reply->deleteLater();
            return;
        }

        const QByteArray webBaseUrl
            = m_apiEnvironment == QStringLiteral("internal")
                  ? QStringLiteral("http://%1:8081").arg(m_internalApiHost).toUtf8()
                  : m_apiBaseUrl.toUtf8();
        const QByteArray callback
            = webBaseUrl + QByteArrayLiteral("/#/auth/callback?login_ticket=")
              + QUrl::toPercentEncoding(ticket);
        emit webLoginUrlReady(QUrl::fromEncoded(callback).toString(QUrl::FullyEncoded));
        reply->deleteLater();
    });
}

void AuthController::refreshCredits()
{
    if (m_creditPreviewMode || m_accessToken.isEmpty() || m_creditsRefreshInFlight)
        return;

    m_creditsRefreshInFlight = true;
    const QString token = m_accessToken;
    QNetworkRequest request(QUrl(m_apiBaseUrl
                                 + apiRoutePath(QStringLiteral("/api/credits/me"),
                                                m_apiEnvironment)));
    disableHttp2(request);
    request.setRawHeader("Authorization", QByteArray("Bearer ") + token.toUtf8());
    logApiRequest("GET", request);
    QNetworkReply *reply = m_network->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply, token]() {
        m_creditsRefreshInFlight = false;
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray raw = reply->readAll();
        logApiResponse(reply, raw);
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(raw, &parseError);
        if (token != m_accessToken) {
            reply->deleteLater();
            return;
        }
        if (status == 401) {
            setErrorMessage(QStringLiteral("登录已失效，请重新登录"));
            clearSession();
            reply->deleteLater();
            return;
        }
        if (reply->error() != QNetworkReply::NoError || !document.isObject()) {
            reply->deleteLater();
            return;
        }

        const QJsonObject body = document.object();
        const QJsonObject wrappedData = body.value(QStringLiteral("data")).toObject();
        const QJsonObject credits = wrappedData.isEmpty() ? body : wrappedData;
        const QJsonObject wallet = credits.value(QStringLiteral("wallet")).toObject();
        QString balance
            = wallet.value(QStringLiteral("available_balance")).toVariant().toString().trimmed();
        if (balance.isEmpty())
            balance = wallet.value(QStringLiteral("balance")).toVariant().toString().trimmed();
        if (balance.isEmpty())
            balance
                = credits.value(QStringLiteral("credits_balance")).toVariant().toString().trimmed();
        if (!balance.isEmpty() && balance != m_creditsBalance) {
            m_creditsBalance = balance;
            QSettings().setValue(QStringLiteral("auth/creditsBalance"), m_creditsBalance);
            emit creditsBalanceChanged();
        }

        const QVariantList creditLots
            = credits.value(QStringLiteral("credit_lots")).toArray().toVariantList();
        const QVariantList creditPackages
            = credits.value(QStringLiteral("packages")).toArray().toVariantList();
        if (creditLots != m_creditLots || creditPackages != m_creditPackages) {
            m_creditLots = creditLots;
            m_creditPackages = creditPackages;
            emit creditDetailsChanged();
        }
        reply->deleteLater();
    });
}

void AuthController::clearSession()
{
    ++m_modelConfigGeneration;
    m_creditsRefreshTimer.stop();
    m_creditsRefreshInFlight = false;
    const bool wasLoggedIn = m_loggedIn;
    m_loggedIn = false;
    m_accessToken.clear();
    m_refreshToken.clear();
    m_userId.clear();
    m_phone.clear();
    if (!m_creditsBalance.isEmpty()) {
        m_creditsBalance.clear();
        emit creditsBalanceChanged();
    }
    if (!m_creditLots.isEmpty() || !m_creditPackages.isEmpty()) {
        m_creditLots.clear();
        m_creditPackages.clear();
        emit creditDetailsChanged();
    }
    if (m_modelConfigReady) {
        m_modelConfigReady = false;
        emit modelConfigReadyChanged();
    }
    QSettings settings;
    settings.remove(QStringLiteral("auth/accessToken"));
    settings.remove(QStringLiteral("auth/refreshToken"));
    settings.remove(QStringLiteral("auth/userId"));
    settings.remove(QStringLiteral("auth/phone"));
    settings.remove(QStringLiteral("auth/creditsBalance"));
    settings.setValue(QStringLiteral("auth/legacyMigrationCompleted"), true);

    const QStringList legacyApplicationNames = {QStringLiteral("Aether_ClawDESK"),
                                                QStringLiteral("ClawDESK")};
    for (const QString &applicationName : legacyApplicationNames) {
        QSettings legacySettings(QStringLiteral("AetherMED"), applicationName);
        legacySettings.remove(QStringLiteral("auth/accessToken"));
        legacySettings.remove(QStringLiteral("auth/refreshToken"));
        legacySettings.remove(QStringLiteral("auth/userId"));
        legacySettings.remove(QStringLiteral("auth/phone"));
        legacySettings.sync();
    }
    settings.sync();
    emit userChanged();
    if (wasLoggedIn)
        emit loggedInChanged();
}

void AuthController::logout()
{
    if (!m_loggedIn) {
        clearSession();
        return;
    }

    clearSession();
}
