/// \file
/// Normalizes slicer dialect G-code for the embedded RS274 interpreter.

#ifndef GCODECLEAN_HPP
#define GCODECLEAN_HPP

#include <QString>
#include <QStringList>

#include <cmath>

namespace g2m {

/// \returns true for the RS274 G codes qgcoder can turn into canon lines.
///
/// Slicers emit a few printer-only G codes (G280 for Ultimaker homes). Those
/// are not part of RS274 and would abort the run with "G-code out of range".
inline bool isSupportedInterpreterG(int g)
{
    switch (g) {
    case 0: case 1: case 2: case 3: case 4: case 5:
    case 10:
    case 17: case 18: case 19:
    case 20: case 21:
    case 28: case 30:
    case 40: case 41: case 42: case 43: case 49: case 53:
    case 54: case 55: case 56: case 57: case 58: case 59:
    case 64:
    case 70: case 71: case 72: case 73: case 74: case 76:
    case 80: case 81: case 82: case 83: case 84: case 85:
    case 86: case 87: case 88: case 89:
    case 90: case 91: case 92: case 93: case 94: case 95:
    case 96: case 97:
        return true;
    default:
        return false;
    }
}

/// Rewrites one line of slicer G-code into a line the RS274 interpreter can
/// parse. Returns an empty string for lines with nothing left to execute.
///
/// Slicers mix motion with machine and firmware commands the interpreter does
/// not know: M73 progress reports use P/R words with a different meaning to
/// LinuxCNC's M73, M104/M106/M140/... are printer controls, G92 E0 resets an
/// extrusion axis RS274 does not have, and long comment lines overflow the
/// interpreter's line buffer. qgcoder only needs the motion, so drop those
/// commands and their parameters here rather than stopping at the first one.
inline QString interpreterGcodeLine(const QString &line)
{
    QString code = line.trimmed();

    // Comments are not executable. Semicolon comments are by far the most
    // common in slicer output, and some of the metadata comments are longer
    // than the interpreter's 256-character input buffer.
    const int semicolon = code.indexOf(QLatin1Char(';'));
    if (semicolon >= 0)
        code.truncate(semicolon);
    const int parenthesis = code.indexOf(QLatin1Char('('));
    if (parenthesis >= 0)
        code.truncate(parenthesis);
    code = code.trimmed();
    if (code.isEmpty())
        return QString();

    const QStringList words = code.simplified().split(u' ');
    const QString axes = QStringLiteral("XYZABCUVW");

    QStringList kept;
    bool sawMCode = false;
    bool sawG92 = false;
    bool sawAxis = false;

    for (const QString &word : words) {
        if (word.isEmpty())
            continue;

        const QChar first = word.at(0);

        if (first == QLatin1Char('M')) {
            bool ok = false;
            const int m = word.mid(1).toInt(&ok);
            // M2/M30 are the only M codes we need: they give the interpreter
            // a clean program end. Every other M line is printer control or
            // progress reporting and carries parameters RS274 will reject.
            if (ok && (m == 2 || m == 30))
                return QStringLiteral("M2");
            sawMCode = true;
            continue;
        }

        if (first == QLatin1Char('G')) {
            bool ok = false;
            const double g = word.mid(1).toDouble(&ok);
            if (!ok || g != std::floor(g)
                || !isSupportedInterpreterG(static_cast<int>(g)))
                return QString();
            if (static_cast<int>(g) == 92)
                sawG92 = true;
            kept.append(word);
            continue;
        }

        // E is the extruder axis. It has no meaning to the CNC interpreter,
        // so keep the X/Y/Z/F words on the line and discard the extrusion.
        if (first == QLatin1Char('E'))
            continue;

        // Slicers use T0/T1 to select an extruder, not a machine tool. T0 is
        // not in the default LinuxCNC tool table and would abort the run with
        // "Requested tool 0 not found", so do not pass it to the interpreter.
        if (first == QLatin1Char('T')) {
            bool ok = false;
            const double tool = word.mid(1).toDouble(&ok);
            if (!ok || tool == 0.0)
                continue;
            kept.append(word);
            continue;
        }

        if (axes.contains(first)) {
            // Marlin-style "G28 X Y" means home those axes. RS274 expects a
            // coordinate after each axis word, so supply zero for bare axes.
            if (word.size() == 1)
                kept.append(word + QStringLiteral("0"));
            else
                kept.append(word);
            sawAxis = true;
            continue;
        }

        kept.append(word);
    }

    if (sawMCode)
        return QString();
    // "G92 E0" is common between layers; with E removed there is no axis left
    // and RS274 would fail with "All axes missing with g52 or g92".
    if (sawG92 && !sawAxis)
        return QString();
    if (kept.isEmpty())
        return QString();

    const QString cleaned = kept.join(QLatin1Char(' '));
    // Leave room for the interpreter's terminating NUL in its line buffer.
    if (cleaned.size() > 240)
        return QString();
    return cleaned;
}

} // namespace g2m

#endif // GCODECLEAN_HPP
