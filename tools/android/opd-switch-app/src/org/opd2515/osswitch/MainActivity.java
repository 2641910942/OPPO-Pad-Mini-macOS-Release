// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDTouchControl Liquid Glass inspired Android Companion UI for OPPO Pad Mini (OPD2515).
// Adapts automatically to ColorOS Light & Dark mode, centered tablet proportions, frosted
// glass cards with hairline specular borders, segmented default-OS picker, and collapsible logs.

package org.opd2515.osswitch;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.LayerDrawable;
import android.graphics.drawable.RippleDrawable;
import android.content.res.ColorStateList;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class MainActivity extends Activity {
    private static final class Palette {
        final boolean dark;
        final int bgTop;
        final int bgMid;
        final int bgBot;
        final int cardFill;
        final int cardStroke;
        final int divider;
        final int textPrimary;
        final int textSecondary;
        final int textTertiary;
        final int segTrack;
        final int segSelected;
        final int segSelectedStroke;
        final int segSelectedText;
        final int accentBlue;
        final int accentViolet;
        final int okFill;
        final int okText;
        final int warnFill;
        final int warnText;
        final int errFill;
        final int errText;
        final int logBg;
        final int logText;
        final int ripple;

        Palette(boolean dark) {
            this.dark = dark;
            if (dark) {
                bgTop = 0xFF141729;
                bgMid = 0xFF0E111B;
                bgBot = 0xFF090B12;
                cardFill = 0xCC1B1F30;
                cardStroke = 0x26FFFFFF;
                divider = 0x18FFFFFF;
                textPrimary = 0xFFF5F7FC;
                textSecondary = 0xFF9AA4BD;
                textTertiary = 0xFF6B748C;
                segTrack = 0x22FFFFFF;
                segSelected = 0xFF2B314A;
                segSelectedStroke = 0x38FFFFFF;
                segSelectedText = 0xFFFFFFFF;
                accentBlue = 0xFF0A84FF;
                accentViolet = 0xFF7B7CF2;
                okFill = 0x2934D399;
                okText = 0xFF6EE7B7;
                warnFill = 0x29FB923C;
                warnText = 0xFFFDBA74;
                errFill = 0x2BF87171;
                errText = 0xFFFCA5A5;
                logBg = 0xCC0A0D16;
                logText = 0xFFBAC4DC;
                ripple = 0x33FFFFFF;
            } else {
                bgTop = 0xFFEAE8FC;
                bgMid = 0xFFF3F4FA;
                bgBot = 0xFFF6F7FB;
                cardFill = 0xECFFFFFF;
                cardStroke = 0x1A1E293B;
                divider = 0x140F172A;
                textPrimary = 0xFF111827;
                textSecondary = 0xFF5B6478;
                textTertiary = 0xFF8A94A8;
                segTrack = 0x120F172A;
                segSelected = 0xFFFFFFFF;
                segSelectedStroke = 0x140F172A;
                segSelectedText = 0xFF111827;
                accentBlue = 0xFF007AFF;
                accentViolet = 0xFF6D6EF0;
                okFill = 0x1F10B981;
                okText = 0xFF047857;
                warnFill = 0x22F59E0B;
                warnText = 0xFFB45309;
                errFill = 0x1FEF4444;
                errText = 0xFFB91C1C;
                logBg = 0xFFF0F2F8;
                logText = 0xFF334155;
                ripple = 0x22000000;
            }
        }
    }

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final ExecutorService executor = Executors.newSingleThreadExecutor();
    private SwitchRunner runner;
    private Palette pal;
    private LinearLayout contentColumn;

    private TextView vHeaderBadge;
    private TextView btnRefreshIcon;
    private TextView vModel;
    private TextView vCur;
    private TextView vBds;
    private TextView vMacos;
    private TextView vP17;
    private TextView vEf00;
    private TextView vBlocker;

    private LinearLayout btnSwitchMacos;
    private TextView btnSwitchMacosTitle;
    private TextView btnSwitchMacosSub;
    private TextView segAndroid;
    private TextView segMacos;
    private LinearLayout rowGbl;
    private TextView rowGblBadge;
    private TextView logToggle;
    private TextView vLog;

    private OpdSwitchCore.Status lastStatus;
    private boolean isBusy;
    private boolean pendingMacosPrompt;
    private boolean logExpanded;
    private AlertDialog activeDialog;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        runner = new SwitchRunner(this);
        pal = new Palette(isNightMode());
        configureSystemBars();
        buildUi();
        pendingMacosPrompt = consumePromptMacosIntent(getIntent());
        refreshStatus(false);
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        if (consumePromptMacosIntent(intent)) {
            pendingMacosPrompt = true;
            if (!isBusy) {
                refreshStatus(false);
            }
        }
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        dismissActiveDialog();
        // Let any confirmed transaction finish even if the UI is recreated.
        executor.shutdown();
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        if (contentColumn != null) {
            ViewGroup.LayoutParams lp = contentColumn.getLayoutParams();
            int screenW = getResources().getDisplayMetrics().widthPixels;
            int colW = Math.min(screenW - dp(40), dp(540));
            lp.width = colW > 0 ? colW : ViewGroup.LayoutParams.MATCH_PARENT;
            contentColumn.setLayoutParams(lp);
        }
    }

    private boolean isNightMode() {
        int uiMode = getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK;
        return uiMode == Configuration.UI_MODE_NIGHT_YES;
    }

    @SuppressWarnings("deprecation")
    private void configureSystemBars() {
        Window w = getWindow();
        if (android.os.Build.VERSION.SDK_INT < 35) {
            w.setDecorFitsSystemWindows(false);
            w.setStatusBarColor(Color.TRANSPARENT);
            w.setNavigationBarColor(Color.TRANSPARENT);
        }
        View decor = w.getDecorView();
        WindowInsetsController ctrl = decor.getWindowInsetsController();
        if (ctrl != null) {
            int lightFlags = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                    | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
            ctrl.setSystemBarsAppearance(pal.dark ? 0 : lightFlags, lightFlags);
        }
    }

    private static boolean consumePromptMacosIntent(Intent intent) {
        if (intent != null && OpdSwitchCore.ACTION_PROMPT_MACOS.equals(intent.getAction())) {
            intent.setAction(Intent.ACTION_MAIN);
            return true;
        }
        return false;
    }

    private void dismissActiveDialog() {
        if (activeDialog != null) {
            if (activeDialog.isShowing()) {
                activeDialog.dismiss();
            }
            activeDialog = null;
        }
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    private GradientDrawable pill(int fillColor, int radiusDp, int strokeColor, int strokePx) {
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(fillColor);
        gd.setCornerRadius(dp(radiusDp));
        if (strokePx > 0) {
            gd.setStroke(strokePx, strokeColor);
        }
        return gd;
    }

    private Drawable glassCardBg(int radiusDp) {
        return pill(pal.cardFill, radiusDp, pal.cardStroke, Math.max(1, dp(1)));
    }

    private Drawable primaryGradientBg() {
        GradientDrawable grad = new GradientDrawable(
                GradientDrawable.Orientation.TL_BR,
                new int[]{pal.accentViolet, pal.accentBlue}
        );
        grad.setCornerRadius(dp(18));
        grad.setStroke(Math.max(1, dp(1)), 0x48FFFFFF);
        return new RippleDrawable(ColorStateList.valueOf(0x40FFFFFF), grad, null);
    }

    private Drawable glassBackdrop() {
        return new GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM,
                new int[]{pal.bgTop, pal.bgMid, pal.bgBot}
        );
    }

    private Drawable buildEmblemDrawable() {
        Drawable bg = getDrawable(R.drawable.ic_launcher_bg);
        Drawable fg = getDrawable(R.drawable.ic_launcher_fg);
        if (bg == null || fg == null) {
            return pill(pal.accentViolet, 14, 0x44FFFFFF, 1);
        }
        return new LayerDrawable(new Drawable[]{bg, fg});
    }

    private LinearLayout.LayoutParams halfRowParams(boolean isLeft) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        if (isLeft) {
            lp.rightMargin = dp(4);
        } else {
            lp.leftMargin = dp(4);
        }
        return lp;
    }

    private void buildUi() {
        ScrollView scroll = new ScrollView(this);
        scroll.setBackground(glassBackdrop());
        scroll.setFillViewport(true);

        FrameLayout outer = new FrameLayout(this);
        final int pad = dp(20);
        outer.setPadding(pad, pad, pad, pad);
        outer.setOnApplyWindowInsetsListener((v, insets) -> {
            int top = insets.getInsets(WindowInsets.Type.systemBars()).top;
            int bottom = insets.getInsets(WindowInsets.Type.systemBars()).bottom;
            int left = insets.getInsets(WindowInsets.Type.systemBars()).left;
            int right = insets.getInsets(WindowInsets.Type.systemBars()).right;
            v.setPadding(pad + left, pad + top, pad + right, pad + bottom);
            return insets;
        });

        int screenW = getResources().getDisplayMetrics().widthPixels;
        int colW = Math.min(screenW - dp(40), dp(540));
        LinearLayout col = new LinearLayout(this);
        contentColumn = col;
        col.setOrientation(LinearLayout.VERTICAL);
        FrameLayout.LayoutParams colLp = new FrameLayout.LayoutParams(
                colW > 0 ? colW : ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER_HORIZONTAL
        );
        outer.addView(col, colLp);

        // ---- 1. Header (OPDTouchControl style: Liquid Glass emblem + title + status capsule + refresh) ----
        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);
        header.setPadding(dp(2), dp(4), dp(2), dp(18));

        ImageView iconView = new ImageView(this);
        iconView.setImageDrawable(buildEmblemDrawable());
        iconView.setScaleType(ImageView.ScaleType.CENTER_CROP);
        iconView.setClipToOutline(true);
        iconView.setOutlineProvider(new android.view.ViewOutlineProvider() {
            @Override
            public void getOutline(View view, android.graphics.Outline outline) {
                outline.setRoundRect(0, 0, view.getWidth(), view.getHeight(), dp(14));
            }
        });
        iconView.setElevation(dp(4));
        LinearLayout.LayoutParams iconLp = new LinearLayout.LayoutParams(dp(50), dp(50));
        iconLp.rightMargin = dp(14);
        header.addView(iconView, iconLp);

        LinearLayout titleBox = new LinearLayout(this);
        titleBox.setOrientation(LinearLayout.VERTICAL);
        TextView title = new TextView(this);
        title.setText("OPD 控制面板");
        title.setTextColor(pal.textPrimary);
        title.setTextSize(21f);
        title.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
        titleBox.addView(title);

        TextView subtitle = new TextView(this);
        subtitle.setText("OPPO Pad Mini · Android ↔ macOS");
        subtitle.setTextColor(pal.textSecondary);
        subtitle.setTextSize(12.5f);
        subtitle.setPadding(0, dp(2), 0, 0);
        titleBox.addView(subtitle);
        header.addView(titleBox, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        vHeaderBadge = new TextView(this);
        vHeaderBadge.setText("体检中");
        vHeaderBadge.setTextSize(12f);
        vHeaderBadge.setTypeface(Typeface.DEFAULT_BOLD);
        vHeaderBadge.setPadding(dp(10), dp(5), dp(10), dp(5));
        setCapsule(vHeaderBadge, "体检中", pal.segTrack, pal.textSecondary);
        LinearLayout.LayoutParams badgeLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        badgeLp.rightMargin = dp(8);
        header.addView(vHeaderBadge, badgeLp);

        btnRefreshIcon = new TextView(this);
        btnRefreshIcon.setText("↻");
        btnRefreshIcon.setTextSize(18f);
        btnRefreshIcon.setTextColor(pal.textPrimary);
        btnRefreshIcon.setGravity(Gravity.CENTER);
        btnRefreshIcon.setBackground(new RippleDrawable(
                ColorStateList.valueOf(pal.ripple),
                pill(pal.cardFill, 999, pal.cardStroke, Math.max(1, dp(1))),
                null
        ));
        btnRefreshIcon.setContentDescription("刷新体检");
        btnRefreshIcon.setOnClickListener(v -> refreshStatus(false));
        header.addView(btnRefreshIcon, new LinearLayout.LayoutParams(dp(36), dp(36)));

        col.addView(header, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // ---- 2. Blocker Banner (hidden when healthy) ----
        vBlocker = new TextView(this);
        vBlocker.setTextColor(pal.errText);
        vBlocker.setBackground(pill(pal.errFill, 14, pal.errText & 0x44FFFFFF, Math.max(1, dp(1))));
        vBlocker.setTextSize(13f);
        vBlocker.setLineSpacing(dp(3), 1f);
        vBlocker.setPadding(dp(14), dp(12), dp(14), dp(12));
        vBlocker.setVisibility(View.GONE);
        LinearLayout.LayoutParams blkLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        blkLp.bottomMargin = dp(14);
        col.addView(vBlocker, blkLp);

        // ---- 3. Primary Liquid Glass Action Card (Switch to macOS + Segmented Default OS) ----
        LinearLayout actionCard = new LinearLayout(this);
        actionCard.setOrientation(LinearLayout.VERTICAL);
        actionCard.setBackground(glassCardBg(20));
        actionCard.setElevation(pal.dark ? 0f : dp(3));
        actionCard.setPadding(dp(16), dp(16), dp(16), dp(16));

        btnSwitchMacos = new LinearLayout(this);
        btnSwitchMacos.setOrientation(LinearLayout.VERTICAL);
        btnSwitchMacos.setBackground(primaryGradientBg());
        btnSwitchMacos.setElevation(dp(3));
        btnSwitchMacos.setPadding(dp(18), dp(16), dp(18), dp(16));
        btnSwitchMacos.setClickable(true);
        btnSwitchMacos.setFocusable(true);
        btnSwitchMacos.setOnClickListener(v -> showSwitchMacosDialog());

        LinearLayout ctaTop = new LinearLayout(this);
        ctaTop.setOrientation(LinearLayout.HORIZONTAL);
        ctaTop.setGravity(Gravity.CENTER_VERTICAL);

        btnSwitchMacosTitle = new TextView(this);
        btnSwitchMacosTitle.setText("立即 0 按键切换到 macOS");
        btnSwitchMacosTitle.setTextColor(Color.WHITE);
        btnSwitchMacosTitle.setTextSize(16.5f);
        btnSwitchMacosTitle.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
        ctaTop.addView(btnSwitchMacosTitle, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        TextView ctaArrow = new TextView(this);
        ctaArrow.setText("→");
        ctaArrow.setTextColor(0xE6FFFFFF);
        ctaArrow.setTextSize(18f);
        ctaArrow.setTypeface(Typeface.DEFAULT_BOLD);
        ctaTop.addView(ctaArrow);
        btnSwitchMacos.addView(ctaTop);

        btnSwitchMacosSub = new TextView(this);
        btnSwitchMacosSub.setText("全量体检 · 原子更新 efisp 尾槽 · 清理重启标记");
        btnSwitchMacosSub.setTextColor(0xD8FFFFFF);
        btnSwitchMacosSub.setTextSize(12f);
        btnSwitchMacosSub.setPadding(0, dp(4), 0, 0);
        btnSwitchMacos.addView(btnSwitchMacosSub);

        actionCard.addView(btnSwitchMacos, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // Segmented default-OS bar (macOS Settings .segmented style)
        LinearLayout segHeader = new LinearLayout(this);
        segHeader.setOrientation(LinearLayout.HORIZONTAL);
        segHeader.setGravity(Gravity.CENTER_VERTICAL);
        segHeader.setPadding(dp(2), dp(14), dp(2), dp(8));

        TextView segLabel = new TextView(this);
        segLabel.setText("开机默认系统（仅修改配置，不立即重启）");
        segLabel.setTextColor(pal.textSecondary);
        segLabel.setTextSize(12f);
        segHeader.addView(segLabel);
        actionCard.addView(segHeader);

        LinearLayout segTrack = new LinearLayout(this);
        segTrack.setOrientation(LinearLayout.HORIZONTAL);
        segTrack.setBackground(pill(pal.segTrack, 12, 0, 0));
        segTrack.setPadding(dp(3), dp(3), dp(3), dp(3));

        segAndroid = makeSegmentItem("原厂 Android");
        segAndroid.setOnClickListener(v -> runSetDefault("android"));
        segMacos = makeSegmentItem("macOS");
        segMacos.setOnClickListener(v -> runSetDefault("macos"));

        segTrack.addView(segAndroid, halfRowParams(true));
        segTrack.addView(segMacos, halfRowParams(false));
        actionCard.addView(segTrack, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        LinearLayout.LayoutParams cardLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        cardLp.bottomMargin = dp(16);
        col.addView(actionCard, cardLp);

        // ---- 4. Grouped Section: Hardware & Boot Preflight (macOS Form style) ----
        col.addView(makeSectionTitle("硬件与双系统体检"));

        LinearLayout infoCard = new LinearLayout(this);
        infoCard.setOrientation(LinearLayout.VERTICAL);
        infoCard.setBackground(glassCardBg(18));
        infoCard.setElevation(pal.dark ? 0f : dp(2));
        infoCard.setPadding(dp(16), dp(4), dp(16), dp(4));

        vModel = addFormRow(infoCard, "机型与槽位", true);
        vCur = addFormRow(infoCard, "当前默认系统", true);
        vBds = addFormRow(infoCard, "BDS.efi 引导能力", true);
        vMacos = addFormRow(infoCard, "macOS 引导项", true);
        vP17 = addFormRow(infoCard, "p17 unixnu_esp", true);
        vEf00 = addFormRow(infoCard, "LUN0 EF00 冲突检查", false);

        LinearLayout.LayoutParams infoLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        infoLp.bottomMargin = dp(16);
        col.addView(infoCard, infoLp);

        // ---- 5. Grouped Section: Advanced & Diagnostics ----
        col.addView(makeSectionTitle("高级工具与诊断"));

        LinearLayout advCard = new LinearLayout(this);
        advCard.setOrientation(LinearLayout.VERTICAL);
        advCard.setBackground(glassCardBg(18));
        advCard.setElevation(pal.dark ? 0f : dp(2));
        advCard.setPadding(dp(16), dp(4), dp(16), dp(4));

        // Row A: Enter GBL Fastboot (0x3d)
        rowGbl = new LinearLayout(this);
        rowGbl.setOrientation(LinearLayout.HORIZONTAL);
        rowGbl.setGravity(Gravity.CENTER_VERTICAL);
        rowGbl.setPadding(0, dp(13), 0, dp(13));
        rowGbl.setClickable(true);
        rowGbl.setFocusable(true);
        rowGbl.setOnClickListener(v -> showSwitchGblDialog());

        LinearLayout gblTextBox = new LinearLayout(this);
        gblTextBox.setOrientation(LinearLayout.VERTICAL);
        TextView gblTitle = new TextView(this);
        gblTitle.setText("进入 GBL Fastboot");
        gblTitle.setTextColor(pal.textPrimary);
        gblTitle.setTextSize(14.5f);
        gblTextBox.addView(gblTitle);

        TextView gblSub = new TextView(this);
        gblSub.setText("单次 0x3d 跳转 · 仅新版补丁 BDS 支持");
        gblSub.setTextColor(pal.textSecondary);
        gblSub.setTextSize(11.5f);
        gblSub.setPadding(0, dp(2), 0, 0);
        gblTextBox.addView(gblSub);
        rowGbl.addView(gblTextBox, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        rowGblBadge = new TextView(this);
        rowGblBadge.setTextSize(12f);
        rowGblBadge.setTypeface(Typeface.DEFAULT_BOLD);
        rowGblBadge.setPadding(dp(10), dp(4), dp(10), dp(4));
        setCapsule(rowGblBadge, "0x3d", pal.warnFill, pal.warnText);
        rowGbl.addView(rowGblBadge);
        advCard.addView(rowGbl);

        addDivider(advCard);

        // Row B: Collapsible diagnostic log toggle
        logToggle = new TextView(this);
        logToggle.setText("查看详细体检与操作日志  ▸");
        logToggle.setTextColor(pal.textSecondary);
        logToggle.setTextSize(13.5f);
        logToggle.setPadding(0, dp(13), 0, dp(13));
        logToggle.setClickable(true);
        logToggle.setFocusable(true);
        logToggle.setOnClickListener(v -> setLogExpanded(!logExpanded));
        advCard.addView(logToggle);

        vLog = new TextView(this);
        vLog.setTextColor(pal.logText);
        vLog.setBackground(pill(pal.logBg, 12, pal.cardStroke, Math.max(1, dp(1))));
        vLog.setTypeface(Typeface.MONOSPACE);
        vLog.setTextSize(11f);
        vLog.setLineSpacing(dp(2), 1f);
        vLog.setPadding(dp(12), dp(10), dp(12), dp(10));
        vLog.setTextIsSelectable(true);
        vLog.setText("正在初始化只读体检…");
        vLog.setVisibility(View.GONE);
        LinearLayout.LayoutParams logLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        logLp.bottomMargin = dp(12);
        advCard.addView(vLog, logLp);

        col.addView(advCard, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // Subtle footer caption
        TextView footer = new TextView(this);
        footer.setText("也可在下拉控制中心编辑添加「切换 macOS」快捷瓷贴，或长按桌面图标直达。");
        footer.setTextColor(pal.textTertiary);
        footer.setTextSize(11.5f);
        footer.setGravity(Gravity.CENTER_HORIZONTAL);
        footer.setPadding(dp(8), dp(14), dp(8), dp(6));
        col.addView(footer);

        scroll.addView(outer);
        setContentView(scroll);
        applyButtonStates();
    }

    private TextView makeSectionTitle(String text) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextColor(pal.textSecondary);
        tv.setTextSize(12.5f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
        tv.setPadding(dp(6), 0, dp(6), dp(8));
        return tv;
    }

    private TextView makeSegmentItem(String text) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextColor(pal.textSecondary);
        tv.setTextSize(13.5f);
        tv.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        tv.setGravity(Gravity.CENTER);
        tv.setPadding(dp(10), dp(9), dp(10), dp(9));
        tv.setClickable(true);
        tv.setFocusable(true);
        return tv;
    }

    private void addDivider(LinearLayout parent) {
        View d = new View(this);
        d.setBackgroundColor(pal.divider);
        parent.addView(d, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(1) / 2)));
    }

    private TextView addFormRow(LinearLayout parent, String label, boolean withDivider) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(0, dp(12), 0, dp(12));

        TextView k = new TextView(this);
        k.setText(label);
        k.setTextColor(pal.textPrimary);
        k.setTextSize(14f);
        row.addView(k, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        TextView v = new TextView(this);
        v.setText("检测中");
        v.setTextColor(pal.textSecondary);
        v.setTextSize(12.5f);
        v.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        v.setPadding(dp(10), dp(4), dp(10), dp(4));
        row.addView(v, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        parent.addView(row);
        if (withDivider) {
            addDivider(parent);
        }
        return v;
    }

    private void setCapsule(TextView tv, String text, int fill, int fg) {
        tv.setText(text);
        tv.setTextColor(fg);
        tv.setBackground(pill(fill, 999, 0, 0));
    }

    private void setLogExpanded(boolean expanded) {
        logExpanded = expanded;
        vLog.setVisibility(expanded ? View.VISIBLE : View.GONE);
        logToggle.setText(expanded ? "收起详细体检与操作日志  ▾" : "查看详细体检与操作日志  ▸");
    }

    private void setBusy(boolean busy) {
        isBusy = busy;
        applyButtonStates();
    }

    private void applyButtonStates() {
        boolean readyMac = !isBusy && lastStatus != null && lastStatus.readyMacos;
        boolean readyAnd = !isBusy && lastStatus != null && lastStatus.readyAndroid;
        boolean readyGbl = !isBusy && lastStatus != null && lastStatus.readyGbl;

        btnSwitchMacos.setEnabled(readyMac);
        btnSwitchMacos.setAlpha(readyMac ? 1.0f : 0.42f);

        String cur = lastStatus != null ? lastStatus.curKind : "";
        styleSegment(segAndroid, "android".equals(cur), readyAnd);
        styleSegment(segMacos, "macos".equals(cur), readyMac);

        rowGbl.setEnabled(readyGbl);
        rowGbl.setAlpha(readyGbl ? 1.0f : 0.42f);

        btnRefreshIcon.setEnabled(!isBusy);
        btnRefreshIcon.setAlpha(isBusy ? 0.42f : 1.0f);
    }

    private void styleSegment(TextView seg, boolean selected, boolean enabled) {
        seg.setEnabled(enabled);
        if (selected) {
            seg.setBackground(pill(pal.segSelected, 9, pal.segSelectedStroke, Math.max(1, dp(1))));
            seg.setTextColor(pal.segSelectedText);
            seg.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
            seg.setElevation(pal.dark ? 0f : dp(1));
        } else {
            seg.setBackground(null);
            seg.setTextColor(pal.textSecondary);
            seg.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
            seg.setElevation(0f);
        }
        seg.setAlpha(enabled ? 1.0f : 0.45f);
    }

    private boolean showPendingWrite() {
        if (!SwitchRunner.writePending()) return false;
        pendingMacosPrompt = false;
        lastStatus = null;
        setCapsule(vCur, "待刷新", pal.warnFill, pal.warnText);
        setBusy(false); // Only refresh remains enabled, including after Activity recreation.
        setCapsule(vHeaderBadge, "切换中", pal.warnFill, pal.warnText);
        vBlocker.setText(SwitchRunner.pendingMessage());
        vBlocker.setVisibility(View.VISIBLE);
        vLog.setText(SwitchRunner.pendingMessage());
        return true;
    }

    private void showWriteFailure(SwitchRunner.ExecResult res) {
        if (showPendingWrite()) {
            setLogExpanded(true);
            vLog.setText("exit=" + res.exitCode + "\n" + res.stdout + res.stderr);
            return;
        }
        lastStatus = null;
        setCapsule(vCur, "待刷新", pal.warnFill, pal.warnText);
        setBusy(false);
        setLogExpanded(true);
        setCapsule(vHeaderBadge, res.exitCode == 75 ? "切换忙，请刷新" : "请重新体检",
                pal.warnFill, pal.warnText);
        vBlocker.setText("未能确认操作成功，请刷新体检结果后再决定是否重试。");
        vBlocker.setVisibility(View.VISIBLE);
        vLog.setText("exit=" + res.exitCode + "\n" + res.stdout + res.stderr);
    }

    private void refreshStatus(final boolean keepLog) {
        if (isBusy || showPendingWrite()) return;
        setBusy(true);
        setCapsule(vHeaderBadge, "体检中", pal.segTrack, pal.textSecondary);
        if (!keepLog) {
            vLog.setText("正在通过 Root 执行只读体检…");
        }
        executor.execute(() -> {
            final SwitchRunner.ExecResult res = runner.run("status", "--json");
            mainHandler.post(() -> {
                if (isFinishing() || isDestroyed() || showPendingWrite()) return;
                setBusy(false);

                boolean rootDenied = OpdSwitchCore.isRootDenied(res.exitCode, res.stdout, res.stderr);
                OpdSwitchCore.Status st = (res.exitCode == 0) ? OpdSwitchCore.Status.parseJson(res.stdout.trim()) : null;
                lastStatus = st;

                if (st != null) {
                    setCapsule(vModel, st.model + " · " + st.slot, pal.segTrack, pal.textPrimary);
                    setCapsule(vCur, OpdSwitchCore.formatCurDefaultLabel(st),
                            "foreign".equals(st.curKind) ? pal.errFill : pal.okFill,
                            "foreign".equals(st.curKind) ? pal.errText : pal.okText);
                    setCapsule(vBds, OpdSwitchCore.formatBdsLabel(st),
                            (st.bdsSfb1 && st.bdsMz) ? pal.okFill : pal.errFill,
                            (st.bdsSfb1 && st.bdsMz) ? pal.okText : pal.errText);
                    setCapsule(vMacos, st.macosEfiOk ? "已就绪" : "未检测到",
                            st.macosEfiOk ? pal.okFill : pal.errFill,
                            st.macosEfiOk ? pal.okText : pal.errText);
                    setCapsule(vP17, OpdSwitchCore.formatP17Label(st),
                            st.isP17Healthy() ? pal.okFill : pal.errFill,
                            st.isP17Healthy() ? pal.okText : pal.errText);
                    setCapsule(vEf00, OpdSwitchCore.formatEf00Label(st),
                            st.isLun0Ef00Healthy() ? pal.okFill : pal.errFill,
                            st.isLun0Ef00Healthy() ? pal.okText : pal.errText);

                    setCapsule(rowGblBadge, st.readyGbl ? "可用 0x3d" : "原版 BDS 不可用",
                            st.readyGbl ? pal.warnFill : pal.segTrack,
                            st.readyGbl ? pal.warnText : pal.textTertiary);

                    String blockerMsg = OpdSwitchCore.formatBlockerExplanation(st, false);
                    if (!blockerMsg.isEmpty()) {
                        vBlocker.setText(blockerMsg);
                        vBlocker.setVisibility(View.VISIBLE);
                        setCapsule(vHeaderBadge, "已拦截", pal.errFill, pal.errText);
                    } else {
                        vBlocker.setVisibility(View.GONE);
                        setCapsule(vHeaderBadge, "已就绪", pal.okFill, pal.okText);
                    }
                    if (!keepLog) {
                        vLog.setText(res.stdout.trim());
                    }
                } else {
                    String blockerMsg = OpdSwitchCore.formatBlockerExplanation(null, rootDenied);
                    vBlocker.setText(blockerMsg);
                    vBlocker.setVisibility(View.VISIBLE);
                    setCapsule(vHeaderBadge, rootDenied ? "需 Root" : "体检异常", pal.errFill, pal.errText);
                    setCapsule(vModel, "未读取", pal.errFill, pal.errText);
                    setCapsule(vCur, "未读取", pal.errFill, pal.errText);
                    setCapsule(vBds, "未读取", pal.errFill, pal.errText);
                    setCapsule(vMacos, "未读取", pal.errFill, pal.errText);
                    setCapsule(vP17, "未读取", pal.errFill, pal.errText);
                    setCapsule(vEf00, "未读取", pal.errFill, pal.errText);
                    setCapsule(rowGblBadge, "不可用", pal.segTrack, pal.textTertiary);
                    if (!keepLog) {
                        vLog.setText("exit=" + res.exitCode + (res.timedOut ? " (timeout)" : "") + "\n"
                                + res.stderr + res.stdout);
                    }
                }
                applyButtonStates();

                if (pendingMacosPrompt) {
                    pendingMacosPrompt = false;
                    if (st != null && st.readyMacos) {
                        showSwitchMacosDialog();
                    }
                }
            });
        });
    }

    private void showSwitchMacosDialog() {
        if (isBusy || lastStatus == null || !lastStatus.readyMacos) return;
        dismissActiveDialog();
        activeDialog = new AlertDialog.Builder(this)
                .setTitle("确认 0 按键切换到 macOS？")
                .setMessage("将经全量安全校验后更新 efisp 尾槽为 macOS，并内存态解绑 qcom-reboot-reason / 清理重启标记，不会触碰 BDS.efi 主体。")
                .setNegativeButton("取消", null)
                .setPositiveButton("立即重启进 macOS", (d, w) -> runSwitchAction("to-macos", "正在更新 efisp 尾槽并准备重启进 macOS…"))
                .create();
        activeDialog.show();
    }

    private void showSwitchGblDialog() {
        if (isBusy || lastStatus == null || !lastStatus.readyGbl) return;
        dismissActiveDialog();
        activeDialog = new AlertDialog.Builder(this)
                .setTitle("确认 0 按键进入 GBL Fastboot？")
                .setMessage("将写入 sdam@7148 = 0x3d 并直接重启进入 GBL SuperFb Fastboot（不会改写默认启动系统）。")
                .setNegativeButton("取消", null)
                .setPositiveButton("立即进入 Fastboot", (d, w) -> runSwitchAction("to-gbl", "正在写入 0x3d 并进入 GBL Fastboot…"))
                .create();
        activeDialog.show();
    }

    private void runSwitchAction(final String subcmd, String progressMsg) {
        if (isBusy || showPendingWrite()) return;
        pendingMacosPrompt = false;
        dismissActiveDialog();
        setBusy(true);
        setLogExpanded(true);
        vLog.setText(progressMsg);
        executor.execute(() -> {
            final SwitchRunner.ExecResult res = runner.run(subcmd);
            mainHandler.post(() -> {
                if (isFinishing() || isDestroyed()) return;
                if (res.exitCode == 0) {
                    setCapsule(vHeaderBadge, "正在重启", pal.segTrack, pal.textPrimary);
                    vLog.setText("系统已接受重启请求，请等待启动完成。");
                    return; // Do not re-enable the switch while reboot is pending.
                }
                showWriteFailure(res);
            });
        });
    }

    private void runSetDefault(final String targetOs) {
        if (isBusy || showPendingWrite()) return;
        setBusy(true);
        vLog.setText("正在将默认启动系统设为 " + targetOs + "（不重启）…");
        executor.execute(() -> {
            final SwitchRunner.ExecResult res = runner.run("set-default", targetOs);
            mainHandler.post(() -> {
                if (isFinishing() || isDestroyed()) return;
                if (res.exitCode != 0) {
                    showWriteFailure(res);
                    return;
                }
                setBusy(false);
                vLog.setText("exit=" + res.exitCode + "\n" + res.stdout + res.stderr);
                refreshStatus(true);
            });
        });
    }
}
