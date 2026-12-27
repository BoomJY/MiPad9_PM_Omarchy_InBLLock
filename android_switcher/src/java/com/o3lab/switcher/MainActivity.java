package com.o3lab.switcher;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.BufferedReader;
import java.io.InputStreamReader;

public class MainActivity extends Activity {
    private TextView statusView;
    private Button retryBtn;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private volatile boolean launching = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(Gravity.CENTER);
        root.setBackgroundColor(Color.parseColor("#1A1B26"));
        root.setPadding(64, 64, 64, 64);

        TextView title = new TextView(this);
        title.setText("OMARCHY");
        title.setTextColor(Color.parseColor("#7AA2F7"));
        title.setTextSize(36f);
        title.setTypeface(Typeface.MONOSPACE, Typeface.BOLD);
        title.setGravity(Gravity.CENTER);
        root.addView(title);

        statusView = new TextView(this);
        statusView.setText("正在切换到 Omarchy 桌面…");
        statusView.setTextColor(Color.parseColor("#C0CAF5"));
        statusView.setTextSize(16f);
        statusView.setGravity(Gravity.CENTER);
        statusView.setPadding(0, 32, 0, 48);
        root.addView(statusView);

        retryBtn = new Button(this);
        retryBtn.setText("重新切换");
        retryBtn.setVisibility(View.GONE);
        retryBtn.setOnClickListener(v -> launchOmarchy());
        root.addView(retryBtn);

        setContentView(root);
        launchOmarchy();
    }

    private void launchOmarchy() {
        if (launching) return;
        launching = true;
        retryBtn.setVisibility(View.GONE);
        statusView.setText("正在拉起容器与 Direct-DRM 桌面…\n（几秒后屏幕会切换）");

        new Thread(() -> {
            String cmd = "/data/local/omarchy/o3-native start && /data/local/omarchy/o3-native desktop start";
            StringBuilder out = new StringBuilder();
            int rc = -1;
            try {
                Process p = new ProcessBuilder("su", "-c", cmd).redirectErrorStream(true).start();
                BufferedReader br = new BufferedReader(new InputStreamReader(p.getInputStream()));
                String line;
                while ((line = br.readLine()) != null) {
                    if (out.length() < 800) out.append(line).append("\n");
                }
                rc = p.waitFor();
            } catch (Exception e) {
                out.append("Exception: ").append(e.getMessage());
            }
            final int frc = rc;
            final String fout = out.toString().trim();
            ui.post(() -> {
                launching = false;
                if (frc == 0) {
                    statusView.setText("已启动，正在切换显示…");
                    ui.postDelayed(this::finish, 2000);
                } else {
                    statusView.setText("切换失败 (rc=" + frc + ")\n请确认临时 root 已激活。\n\n" + fout);
                    retryBtn.setVisibility(View.VISIBLE);
                }
            });
        }).start();
    }
}
