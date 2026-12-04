/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 *
 * Writes what Imager would put on the card for a settings file, so the
 * wifi_sim harness can feed it to the real netplan, rpi-preseed and
 * imager_custom.
 *
 *   customisation_dump SETTINGS.json OUTDIR
 */

#include "customization_generator.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <cstdio>

using rpi_imager::CustomisationGenerator;

static bool writeFile(const QString &path, const QByteArray &data)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    return f.write(data) == data.size();
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s SETTINGS.json OUTDIR\n", argv[0]);
        return 2;
    }
    QFile in(QString::fromLocal8Bit(argv[1]));
    if (!in.open(QIODevice::ReadOnly)) {
        std::fprintf(stderr, "cannot read %s\n", argv[1]);
        return 1;
    }
    const QVariantMap settings = QJsonDocument::fromJson(in.readAll()).object().toVariantMap();
    const QDir out(QString::fromLocal8Bit(argv[2]));
    if (!out.mkpath(QStringLiteral(".")))
        return 1;

    const bool ok =
        writeFile(out.filePath(QStringLiteral("firstrun.sh")),
                  CustomisationGenerator::generateSystemdScript(settings))
        && writeFile(out.filePath(QStringLiteral("network-config")),
                     CustomisationGenerator::generateCloudInitNetworkConfig(settings, true))
        && writeFile(out.filePath(QStringLiteral("rpi-preseed.toml")),
                     CustomisationGenerator::generateRpiPreseedToml(settings));
    return ok ? 0 : 1;
}
