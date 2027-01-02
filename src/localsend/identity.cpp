// SPDX-License-Identifier: GPL-3.0-or-later
#include "identity_p.h"
#include <QSslKey>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <memory>

namespace MauiKit::Share {
QSslConfiguration localSendIdentity()
{
    // LocalSend v2 identifies this session by the digest of its self-signed certificate.
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_RSA_gen(2048), EVP_PKEY_free);
    std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
    if (!key || !cert || !X509_set_version(cert.get(), 2)
        || !ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1)
        || !X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600)
        || !X509_gmtime_adj(X509_getm_notAfter(cert.get()), 86400)
        || !X509_set_pubkey(cert.get(), key.get()))
        return {};
    auto *name = X509_get_subject_name(cert.get());
    if (!name || !X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char *>("LocalSend User"), -1, -1, 0)
        || !X509_set_issuer_name(cert.get(), name) || X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0)
        return {};

    unsigned char *der = nullptr;
    const int size = i2d_X509(cert.get(), &der);
    if (size <= 0)
        return {};
    const QSslCertificate certificate(QByteArray::fromRawData(reinterpret_cast<char *>(der), size), QSsl::Der);
    OPENSSL_free(der);
    der = nullptr;
    const int length = i2d_PrivateKey(key.get(), &der);
    if (length <= 0)
        return {};
    const QSslKey privateKey(QByteArray::fromRawData(reinterpret_cast<char *>(der), length), QSsl::Rsa, QSsl::Der);
    OPENSSL_clear_free(der, length);
    if (certificate.isNull() || privateKey.isNull())
        return {};
    auto tls = QSslConfiguration::defaultConfiguration();
    tls.setLocalCertificate(certificate);
    tls.setPrivateKey(privateKey);
    tls.setProtocol(QSsl::TlsV1_2OrLater);
    tls.setSslOption(QSsl::SslOptionDisableSessionSharing, true);
    tls.setSslOption(QSsl::SslOptionDisableSessionPersistence, true);
    return tls;
}
}
