package com.flind.menu;

import android.app.Activity;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.CompoundButton;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;

public final class Menu {
    static { try { System.loadLibrary("flindphys"); } catch (Throwable t) { t.printStackTrace(); } }

    private static boolean started, armed;
    private static TextView statusTv;
    private static final float[] MIN = {0.5f, 0.5f};
    private static final float[] MAX = {5.0f, 5.0f};
    private static SharedPreferences prefs;
    private static final SeekBar[] bars = new SeekBar[2]; // 0 car weight, 1 car torque
    private static final Switch[] sw = new Switch[9]; // 1 no damage, 3 tires at 0%, 5 torque/weight, 6 MAX GRIP, 7 0% brake, 8 fixed physics

    // call from UnityPlayerActivity.onResume
    public static void start(final Activity a) {
        if (started) return;
        started = true;
        a.getWindow().getDecorView().post(new Runnable() { public void run() { try { build(a); } catch (Throwable t) { t.printStackTrace(); } } });
    }

    private static int dp(Activity a, int v) { return (int) (v * a.getResources().getDisplayMetrics().density + 0.5f); }

    private static void build(final Activity a) {
        prefs = a.getSharedPreferences("flindphys", 0);
        final FrameLayout root = new FrameLayout(a);

        final Button fab = new Button(a);
        fab.setText("F");
        fab.setTextColor(Color.WHITE);
        fab.setAllCaps(false);
        GradientDrawable fb = new GradientDrawable();
        fb.setShape(GradientDrawable.OVAL);
        fb.setColor(0xCC1E1E2E);
        fb.setStroke(dp(a, 2), 0xFF7AA2F7);
        fab.setBackground(fb);
        FrameLayout.LayoutParams flp = new FrameLayout.LayoutParams(dp(a, 44), dp(a, 44));
        flp.gravity = Gravity.TOP | Gravity.START;
        flp.leftMargin = dp(a, 8);
        flp.topMargin = dp(a, 60);
        root.addView(fab, flp);

        final ScrollView scroll = new ScrollView(a);
        final LinearLayout panel = new LinearLayout(a);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setPadding(dp(a, 12), dp(a, 10), dp(a, 12), dp(a, 10));
        GradientDrawable pb = new GradientDrawable();
        pb.setColor(0xE61E1E2E);
        pb.setCornerRadius(dp(a, 12));
        pb.setStroke(dp(a, 1), 0xFF7AA2F7);
        scroll.setBackground(pb);
        scroll.addView(panel);
        FrameLayout.LayoutParams plp = new FrameLayout.LayoutParams(dp(a, 300), dp(a, 300));
        plp.gravity = Gravity.TOP | Gravity.START;
        plp.leftMargin = dp(a, 58);
        plp.topMargin = dp(a, 40);
        scroll.setVisibility(View.GONE);
        root.addView(scroll, plp);

        TextView title = label(a, "FlindPhys", 16);
        title.setTypeface(null, Typeface.BOLD);
        panel.addView(title);

        Button preset = new Button(a);
        preset.setText("FiveM preset");
        preset.setAllCaps(false);
        panel.addView(preset);
        Button stock = new Button(a);
        stock.setText("Stock (all off)");
        stock.setAllCaps(false);
        panel.addView(stock);
        statusTv = label(a, "Hooks: not applied yet", 11);
        panel.addView(statusTv);
        final Handler h = new Handler(Looper.getMainLooper());
        h.postDelayed(new Runnable() {
            public void run() {
                if (armed && scroll.getVisibility() == View.VISIBLE) refreshStatus();
                h.postDelayed(this, 700);
            }
        }, 700);

        sw[3] = toggle(a, panel, "Tires at 0% (slide / FiveM)", 3);
        sw[6] = toggle(a, panel, "MAX GRIP (no drifting)", 6);
        sw[7] = toggle(a, panel, "0% brake (brakes work with 0% tires)", 7);
        sw[8] = toggle(a, panel, "Fixed physics", 8);
        TextView fixedDesc = label(a, "Off = classic FiveM feel: torque keeps pushing the way the car was travelling. On = torque pushes toward where the car faces (after a spin it slows, then drives the way you face).", 10);
        fixedDesc.setTextColor(0xFFAAAAAA);
        panel.addView(fixedDesc);
        sw[5] = toggle(a, panel, "Torque / weight (turns on car hook)", 5);
        bars[0] = slider(a, panel, "Car weight (higher = slower)", 0, 0.5f, 5.0f, 1.0f);
        bars[1] = slider(a, panel, "Car torque (higher = more power)", 1, 0.5f, 5.0f, 1.0f);
        sw[1] = toggle(a, panel, "No body damage", 1);

        preset.setOnClickListener(new View.OnClickListener() {
            public void onClick(View v) {
                set(bars[0], 0.5f, 5.0f, 1.0f);
                set(bars[1], 0.5f, 5.0f, 2.0f);
                sw[6].setChecked(false);
                sw[3].setChecked(true);
                sw[1].setChecked(true);
                sw[5].setChecked(true);
                arm();
            }
        });
        stock.setOnClickListener(new View.OnClickListener() {
            public void onClick(View v) {
                set(bars[0], 0.5f, 5.0f, 1.0f);
                set(bars[1], 0.5f, 5.0f, 1.0f);
                sw[3].setChecked(false);
                sw[6].setChecked(false);
                sw[7].setChecked(false);
                sw[8].setChecked(false);
                sw[1].setChecked(false);
                sw[5].setChecked(false);
                arm();
            }
        });

        // tap = open/close, drag = move the button
        final float[] d = new float[4];
        fab.setOnTouchListener(new View.OnTouchListener() {
            boolean moved;
            public boolean onTouch(View v, MotionEvent e) {
                FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) fab.getLayoutParams();
                switch (e.getActionMasked()) {
                    case MotionEvent.ACTION_DOWN:
                        d[0] = e.getRawX(); d[1] = e.getRawY(); d[2] = lp.leftMargin; d[3] = lp.topMargin; moved = false; return true;
                    case MotionEvent.ACTION_MOVE:
                        float dx = e.getRawX() - d[0], dy = e.getRawY() - d[1];
                        if (Math.abs(dx) > 12 || Math.abs(dy) > 12) moved = true;
                        if (moved) { lp.leftMargin = (int) (d[2] + dx); lp.topMargin = (int) (d[3] + dy); fab.setLayoutParams(lp);
                            FrameLayout.LayoutParams pl = (FrameLayout.LayoutParams) scroll.getLayoutParams();
                            pl.leftMargin = lp.leftMargin + dp(a, 50); pl.topMargin = Math.max(0, lp.topMargin - dp(a, 20)); scroll.setLayoutParams(pl); }
                        return true;
                    case MotionEvent.ACTION_UP:
                        if (!moved) scroll.setVisibility(scroll.getVisibility() == View.VISIBLE ? View.GONE : View.VISIBLE);
                        return true;
                }
                return false;
            }
        });

        a.addContentView(root, new ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
    }

    // Nothing touches the game until the first real interaction with the menu.
    private static void arm() {
        try {
            if (!armed) { armed = true; Native.setBool(2, true); }
            pushAll();
            refreshStatus();
        } catch (Throwable t) {
            if (statusTv != null) statusTv.setText("Native lib not loaded");
        }
    }

    private static void refreshStatus() {
        if (statusTv == null) return;
        try {
            statusTv.setText(Native.debug());
        } catch (Throwable t) {
            statusTv.setText("Native lib not loaded");
        }
    }

    private static void pushAll() {
        for (int i = 0; i < 2; i++) Native.setFloat(i, val(bars[i], MIN[i], MAX[i]));
        Native.setBool(1, sw[1].isChecked());
        Native.setBool(3, sw[3].isChecked());
        Native.setBool(6, sw[6].isChecked());
        Native.setBool(7, sw[7].isChecked());
        Native.setBool(8, sw[8].isChecked());
        Native.setBool(4, sw[5].isChecked() || sw[7].isChecked()); // the car hook follows torque/weight and 0% brake
        Native.setBool(5, sw[5].isChecked());
    }

    private static float val(SeekBar b, float min, float max) { return min + (max - min) * b.getProgress() / 1000f; }
    private static void set(SeekBar b, float min, float max, float v) { b.setProgress(Math.round((v - min) / (max - min) * 1000f)); }

    private static TextView label(Activity a, String t, int sp) {
        TextView tv = new TextView(a);
        tv.setText(t);
        tv.setTextColor(Color.WHITE);
        tv.setTextSize(sp);
        return tv;
    }

    private static Switch toggle(Activity a, LinearLayout p, String name, final int id) {
        Switch s = new Switch(a);
        s.setText(name);
        s.setTextColor(Color.WHITE);
        s.setChecked(prefs.getBoolean("b" + id, false));
        s.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
            public void onCheckedChanged(CompoundButton b, boolean on) {
                prefs.edit().putBoolean("b" + id, on).apply();
                if (on && b.isPressed()) { // sliding (0% tires) and MAX GRIP contradict each other
                    if (id == 6 && sw[3] != null) sw[3].setChecked(false);
                    if (id == 3 && sw[6] != null) sw[6].setChecked(false);
                }
                if (b.isPressed() || armed) arm();
            }
        });
        p.addView(s);
        return s;
    }

    private static SeekBar slider(Activity a, LinearLayout p, final String name, final int id, final float min, final float max, float def) {
        final TextView tv = label(a, "", 13);
        p.addView(tv);
        final SeekBar sb = new SeekBar(a);
        sb.setMax(1000);
        p.addView(sb);
        final String key = "f" + id;
        float saved = prefs.getFloat(key, def);
        sb.setProgress(Math.round((saved - min) / (max - min) * 1000f));
        tv.setText(name + ": " + String.format("%.2f", saved));
        sb.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            public void onProgressChanged(SeekBar s, int prog, boolean user) {
                float v = min + (max - min) * prog / 1000f;
                tv.setText(name + ": " + String.format("%.2f", v));
                prefs.edit().putFloat(key, v).apply();
                if (user || armed) arm();
            }
            public void onStartTrackingTouch(SeekBar s) {}
            public void onStopTrackingTouch(SeekBar s) {}
        });
        return sb;
    }
}
