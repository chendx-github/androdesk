#include "AppSearch.h"

#include <QDebug>
#include <QElapsedTimer>

#include <unicode/translit.h>
#include <unicode/unistr.h>

namespace ad {

namespace {

QHash<QString, AppSearch::Py> g_cache;      // label → 拼音（懒算）
icu::Transliterator *g_trans = nullptr;
bool g_ready = false;
bool g_tried = false;

icu::Transliterator *transliterator() {
    if (g_tried) return g_trans;
    g_tried = true;
    UErrorCode err = U_ZERO_ERROR;
    // Latin-ASCII 去掉声调符号；Lower 统一小写（查询也统一小写后比较）
    g_trans = icu::Transliterator::createInstance("Han-Latin; Latin-ASCII; Lower",
                                                 UTRANS_FORWARD, err);
    if (U_FAILURE(err) || !g_trans) {
        qWarning().noquote() << QStringLiteral("拼音转换不可用（只有字面匹配）：%1")
                                    .arg(QString::fromUtf8(u_errorName(err)));
        g_trans = nullptr;
    }
    g_ready = g_trans != nullptr;
    return g_trans;
}

} // namespace

using Py = AppSearch::Py;

bool AppSearch::available() {
    return transliterator() != nullptr;
}

const Py &AppSearch::pinyinOf(const QString &label) {
    auto it = g_cache.find(label);
    if (it != g_cache.end()) return it.value();
    Py py;
    if (icu::Transliterator *t = transliterator(); t && !label.isEmpty()) {
        icu::UnicodeString us = icu::UnicodeString::fromUTF8(label.toUtf8().constData());
        t->transliterate(us);
        std::string out;
        us.toUTF8String(out);
        QString full;
        bool startOfSyllable = true;
        for (char c : out) {
            if (c == ' ' || c == '\'') {   // ICU 用空格/撇号分音节
                startOfSyllable = true;
                continue;
            }
            full += QLatin1Char(c);
            if (startOfSyllable) {
                py.initials += QLatin1Char(c);
                startOfSyllable = false;
            }
        }
        py.full = full;
    }
    return g_cache.insert(label, py).value();
}

void AppSearch::warm(const QList<CatalogEntry> &all) {
    if (!available()) return;
    QElapsedTimer t;
    t.start();
    int n = 0;
    for (const CatalogEntry &ce : all) {
        if (!g_cache.contains(ce.app.label)) {
            pinyinOf(ce.app.label);
            ++n;
        }
    }
    if (n > 0) {
        qInfo().noquote() << QStringLiteral("拼音索引：新增 %1 个（共 %2），耗时 %3ms")
                                 .arg(n).arg(g_cache.size()).arg(t.elapsed());
    }
}

bool AppSearch::matches(const CatalogEntry &ce, const QString &query) {
    const QString q = query.trimmed().toLower();
    if (q.isEmpty()) return true;

    const QStringList tokens = q.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    const QString label = ce.app.label.toLower();
    const QString pkg = ce.app.pkg.toLower();
    const QString act = ce.app.activity.toLower();
    const Py &py = pinyinOf(ce.app.label);

    for (const QString &tk : tokens) {
        const bool hit = label.contains(tk) || pkg.contains(tk) || act.contains(tk)
                         || py.full.contains(tk) || py.initials.contains(tk);
        if (!hit) return false;
    }
    return true;
}

} // namespace ad
