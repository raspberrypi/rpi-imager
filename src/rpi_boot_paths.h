#ifndef RPI_BOOT_PATHS_H
#define RPI_BOOT_PATHS_H

/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 */

#include <QByteArray>
#include <QString>

namespace rpi_boot {

/**
 * @brief Resolve the on-card path of cmdline.txt from a config.txt.
 *
 * The bootloader reads cmdline.txt relative to os_prefix when that directive
 * is set in config.txt. Tryboot A/B layouts (os_prefix=current/) put the live
 * kernel command line under current/cmdline.txt, so writing to a bare
 * cmdline.txt at the partition root silently has no effect on boot.
 *
 * The directive can appear anywhere in config.txt, and the last one that
 * counts wins. Only unconditional ones count: those before the first section
 * header, and those under any [all] section. Directives inside any other
 * filter ([pi4], [cm4], [gpio4=1]...) are ignored, because applying them
 * unconditionally would misdirect writes on hardware those filters would
 * not have matched.
 *
 * Path traversal and non-slash cmdline= overrides are refused back to the
 * default "cmdline.txt", so a hostile or garbled config cannot redirect
 * writes outside the boot partition.
 */
inline QString cmdlineFilePath(const QByteArray &config)
{
    QByteArray prefix;
    QByteArray cmdlineName;
    bool inUnconditional = true;

    const QList<QByteArray> lines = config.split('\n');
    for (QByteArray line : lines) {
        // Strip trailing CR: config.txt round-tripped through Windows tools
        // is CRLF, and a bare '\r' at the end of a value would be read as
        // part of os_prefix and never match any real directory on the card.
        while (!line.isEmpty() && line.endsWith('\r'))
            line.chop(1);

        // Strip inline '#' comments: "os_prefix=current/  # A/B" must not
        // leave the " # A/B" fragment bound into the resolved path.
        int hash = line.indexOf('#');
        if (hash >= 0)
            line = line.left(hash);

        QByteArray trimmed = line.trimmed();
        if (trimmed.isEmpty())
            continue;

        if (trimmed.startsWith('[') && trimmed.endsWith(']')) {
            const QByteArray section = trimmed.mid(1, trimmed.size() - 2).trimmed();
            inUnconditional = (section == "all");
            continue;
        }

        if (!inUnconditional)
            continue;

        int eq = trimmed.indexOf('=');
        if (eq <= 0)
            continue;
        const QByteArray key = trimmed.left(eq).trimmed();
        const QByteArray value = trimmed.mid(eq + 1).trimmed();

        if (key == "os_prefix")
            prefix = value;
        else if (key == "cmdline")
            cmdlineName = value;
    }

    // Normalise the prefix: strip a leading '/' (config.txt treats values
    // as card-relative, and DeviceWrapperFatPartition rejects an empty
    // leading component), and make sure it ends with '/' so it joins
    // cleanly with the filename. '..' or '.' in the prefix is a traversal
    // attempt; fall back to the bare default.
    while (prefix.startsWith('/'))
        prefix = prefix.mid(1);
    if (!prefix.isEmpty() && !prefix.endsWith('/'))
        prefix.append('/');
    for (const QByteArray &part : prefix.split('/')) {
        if (part == ".." || part == ".") {
            prefix.clear();
            break;
        }
    }

    // cmdline= overrides the filename, but only as a bare filename inside
    // the prefix: a value with a slash, '.' or '..' is treated as garbled
    // and the default name is used instead.
    QByteArray name = cmdlineName.isEmpty() ? QByteArray("cmdline.txt") : cmdlineName;
    if (name.contains('/') || name == "." || name == "..")
        name = "cmdline.txt";

    return QString::fromUtf8(prefix + name);
}

} // namespace rpi_boot

#endif // RPI_BOOT_PATHS_H
