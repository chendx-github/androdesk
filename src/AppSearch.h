// AppSearch —— 开始菜单的检索：中文/拼音/首字母/包名/组件名。
//
// 为什么自己算拼音：桌面端没有 Android 的 ICU 中文环境，但应用名基本都是中文，
// 只按字面匹配等于"必须用输入法打中文才能搜"，而搜应用的习惯是打拼音。
// ICU 的 Han-Latin 转换（Android 侧同款思路）实测 0.05ms/个名字，
// 75 个应用一次全算也就 4ms，所以不搞后台预热，按需懒算 + 缓存即可。
//
// 匹配规则（全部小写）：
//   · 字面：label / pkg / activity 含查询串
//   · 全拼：label 的拼音连写（weixin）含查询串
//   · 首字母：每个音节首字母连写（wx）含查询串
//   多个关键字用空格分开时，**每个**都要命中（"tencent 会议" 这种混写也能搜到）
#pragma once

#include "AppCatalog.h"

#include <QHash>
#include <QString>

namespace ad {

class AppSearch {
public:
    // 预先给一批应用建索引（目录更新时调一次；失败也不影响字面匹配）
    static void warm(const QList<CatalogEntry> &all);
    static bool matches(const CatalogEntry &ce, const QString &query);

    // 一个名字的拼音：全拼连写 + 音节首字母连写（缓存单位，公开给实现文件用）
    struct Py {
        QString full;       // weixin
        QString initials;   // wx
    };

private:
    static const Py &pinyinOf(const QString &label);
    static bool available();       // ICU 是否可用（不可用则只有字面匹配）
};

} // namespace ad
