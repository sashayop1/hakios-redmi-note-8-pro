package com.hakios.switcher;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.BufferedReader;
import java.io.InputStreamReader;

public class MainActivity extends Activity {
    private TextView statusView;
    private Button bootBtn;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(Gravity.CENTER);
        root.setBackgroundColor(Color.parseColor("#0D1117"));
        int pad = dp(28);
        root.setPadding(pad, pad, pad, pad);

        TextView title = new TextView(this);
        title.setText("HakiOS Dual-Boot");
        title.setTextColor(Color.WHITE);
        title.setTextSize(28);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setGravity(Gravity.CENTER);
        root.addView(title);

        TextView sub = new TextView(this);
        sub.setText("begonia (MT6785) • iOS 16.5 / XNU 22.5.0");
        sub.setTextColor(Color.parseColor("#8B949E"));
        sub.setTextSize(14);
        sub.setGravity(Gravity.CENTER);
        sub.setPadding(0, dp(8), 0, dp(28));
        root.addView(sub);

        statusView = new TextView(this);
        statusView.setText("Проверка root и HKPL payload...");
        statusView.setTextColor(Color.parseColor("#58A6FF"));
        statusView.setTextSize(14);
        statusView.setGravity(Gravity.CENTER);
        statusView.setPadding(0, 0, 0, dp(24));
        root.addView(statusView);

        bootBtn = new Button(this);
        bootBtn.setText("Перезагрузить в iOS");
        bootBtn.setTextColor(Color.WHITE);
        bootBtn.setTextSize(18);
        bootBtn.setTypeface(Typeface.DEFAULT_BOLD);
        bootBtn.setAllCaps(false);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.parseColor("#238636"));
        bg.setCornerRadius(dp(14));
        bootBtn.setBackground(bg);
        bootBtn.setPadding(dp(24), dp(16), dp(24), dp(16));
        bootBtn.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                bootIntoIos();
            }
        });
        root.addView(bootBtn);

        TextView note = new TextView(this);
        note.setText("Для возврата в Android из iOS достаточно перезагрузить телефон.");
        note.setTextColor(Color.parseColor("#8B949E"));
        note.setTextSize(13);
        note.setGravity(Gravity.CENTER);
        note.setPadding(0, dp(24), 0, 0);
        root.addView(note);

        setContentView(root);
        checkEnvironment();
    }

    private void checkEnvironment() {
        new Thread(new Runnable() {
            @Override
            public void run() {
                final String msg = runSuCheck();
                runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        statusView.setText(msg);
                    }
                });
            }
        }).start();
    }

    private String runSuCheck() {
        try {
            Process p = Runtime.getRuntime().exec(new String[]{
                "su", "-c",
                "ls /dev/pmsg0 >/dev/null 2>&1 && echo OK_PMSG || echo NO_PMSG"
            });
            BufferedReader br = new BufferedReader(new InputStreamReader(p.getInputStream()));
            String line = br.readLine();
            int rc = p.waitFor();
            if (rc == 0 && "OK_PMSG".equals(line)) {
                return "Root и /dev/pmsg0 готовы";
            }
            return "Root/pmsg0 статус: rc=" + rc + " (" + line + ")";
        } catch (Exception e) {
            return "Ошибка проверки su: " + e.getMessage();
        }
    }

    private void bootIntoIos() {
        bootBtn.setEnabled(false);
        statusView.setText("Запись HAKIOS:BOOT-XNU в /dev/pmsg0 и перезагрузка...");
        new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    Process p = Runtime.getRuntime().exec(new String[]{
                        "su", "-c",
                        "printf HAKIOS:BOOT-XNU > /dev/pmsg0 && sync && reboot"
                    });
                    final int rc = p.waitFor();
                    if (rc != 0) {
                        runOnUiThread(new Runnable() {
                            @Override
                            public void run() {
                                bootBtn.setEnabled(true);
                                statusView.setText("Ошибка запуска iOS (rc=" + rc + ")");
                            }
                        });
                    }
                } catch (final Exception e) {
                    runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            bootBtn.setEnabled(true);
                            statusView.setText("Ошибка: " + e.getMessage());
                        }
                    });
                }
            }
        }).start();
    }

    private int dp(int v) {
        return (int)(v * getResources().getDisplayMetrics().density + 0.5f);
    }
}
