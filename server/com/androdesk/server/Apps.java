package com.androdesk.server;

import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.drawable.BitmapDrawable;
import android.graphics.drawable.Drawable;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;

/**
 * 可启动 App 清单与图标（shell 身份的 PackageManager 能看到全部已装应用，
 * 不需要 PC 端去拉 APK 解 zip 取 drawable）。
 *
 * 分身（第二个 android user）走 `cmd package query-activities --user N`：
 * 普通 Context 的 PackageManager 只看得到自己的 user。
 */
final class Apps {
    private static final String TAG = "AdbServer";

    /** 返回 [pkg, activity, label] 列表。 */
    static List<String[]> list(int user) {
        List<String[]> out = new ArrayList<>();
        if (user == 0) {
            try {
                PackageManager pm = Main.ctx.getPackageManager();
                Intent it = new Intent(Intent.ACTION_MAIN);
                it.addCategory(Intent.CATEGORY_LAUNCHER);
                List<ResolveInfo> ris = pm.queryIntentActivities(it, 0);
                for (ResolveInfo ri : ris) {
                    if (ri.activityInfo == null || ri.activityInfo.name == null) continue;
                    String label = ri.loadLabel(pm) != null ? ri.loadLabel(pm).toString()
                            : ri.activityInfo.packageName;
                    out.add(new String[]{ri.activityInfo.packageName, ri.activityInfo.name, label});
                }
            } catch (Throwable t) {
                Log.e(TAG, "queryIntentActivities 失败", t);
            }
        } else {
            // 分身用户：普通 PackageManager 只看得到自己的 user，必须走 cmd package --user N。
            // 实测输出是 "ActivityInfo: / name= / packageName:" 分行的结构（不是 package=pkg/act），
            // 而且 ApplicationInfo 块里也有 name=/packageName=，所以要按块头区分。
            String dump = exec("cmd package query-activities --user " + user
                    + " -a android.intent.action.MAIN -c android.intent.category.LAUNCHER");
            boolean inActivity = false;
            String name = null;
            for (String line : dump.split("\n")) {
                String t = line.trim();
                if (t.equals("ActivityInfo:")) {
                    inActivity = true;
                    name = null;
                    continue;
                }
                if (t.equals("ApplicationInfo:")) {
                    inActivity = false;
                    continue;
                }
                if (!inActivity) continue;
                if (t.startsWith("name=")) {
                    name = t.substring(5).trim();
                } else if (t.startsWith("packageName=") && name != null) {
                    String pkg = t.substring("packageName=".length()).trim();
                    if (!pkg.isEmpty()) out.add(new String[]{pkg, name, pkg});
                    name = null;
                    inActivity = false;
                }
            }
            // 分身的应用名与主用户相同，用主用户的 PackageManager 反查标签
            for (String[] a : out) a[2] = Apps.label(a[0]);
        }
        // 去重 + 按名字排序（同一 App 多个 launcher 入口只留第一个）
        java.util.LinkedHashMap<String, String[]> uniq = new java.util.LinkedHashMap<>();
        for (String[] a : out) {
            if (!uniq.containsKey(a[0] + "/" + a[1])) uniq.put(a[0] + "/" + a[1], a);
        }
        List<String[]> sorted = new ArrayList<>(uniq.values());
        sorted.sort(Comparator.comparing(x -> x[2].toLowerCase()));
        return sorted;
    }

    /** 应用图标 → PNG 字节（失败返回 null）。 */
    static byte[] icon(String pkg, int size) {
        try {
            PackageManager pm = Main.ctx.getPackageManager();
            Drawable d = pm.getApplicationIcon(pkg);
            int w = Math.max(16, size), h = w;
            Bitmap bmp;
            if (d instanceof BitmapDrawable) {
                bmp = ((BitmapDrawable) d).getBitmap();
            } else {
                bmp = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
                Canvas c = new Canvas(bmp);
                d.setBounds(0, 0, w, h);
                d.draw(c);
            }
            if (bmp.getWidth() != w || bmp.getHeight() != h) {
                bmp = Bitmap.createScaledBitmap(bmp, w, h, true);
            }
            ByteArrayOutputStream bos = new ByteArrayOutputStream();
            bmp.compress(Bitmap.CompressFormat.PNG, 100, bos);
            return bos.toByteArray();
        } catch (Throwable t) {
            Log.w(TAG, "icon 失败 " + pkg + ": " + t);
            return null;
        }
    }

    private static String exec(String cmd) {
        StringBuilder sb = new StringBuilder();
        try {
            Process p = Runtime.getRuntime().exec(new String[]{"/system/bin/sh", "-c", cmd});
            java.io.BufferedReader r = new java.io.BufferedReader(
                    new java.io.InputStreamReader(p.getInputStream()));
            String line;
            while ((line = r.readLine()) != null) sb.append(line).append('\n');
            p.waitFor();
        } catch (Throwable ignore) {
        }
        return sb.toString();
    }

    /** 包 → 应用名（开始菜单/任务栏用，找不到就回退包名）。 */
    static String label(String pkg) {
        try {
            PackageManager pm = Main.ctx.getPackageManager();
            ApplicationInfo ai = pm.getApplicationInfo(pkg, 0);
            CharSequence cs = pm.getApplicationLabel(ai);
            return cs != null ? cs.toString() : pkg;
        } catch (Throwable t) {
            return pkg;
        }
    }

    static PackageInfo info(String pkg) {
        try {
            return Main.ctx.getPackageManager().getPackageInfo(pkg, 0);
        } catch (Throwable t) {
            return null;
        }
    }
}
