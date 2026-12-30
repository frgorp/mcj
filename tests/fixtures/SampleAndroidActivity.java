package com.example.androidtest;

import android.app.Activity;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.view.View;

public class SampleAndroidActivity extends Activity {
    private static final String TAG = "SampleAndroid";
    private int clickCount = 0;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        Log.i(TAG, "Starting on Android API " + Build.VERSION.SDK_INT);

        View v = new View(this);
        v.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View view) {
                clickCount++;
                Log.d(TAG, "Clicked " + clickCount);
            }
        });
        v.setOnClickListener((view) -> {
            clickCount += 2;
        });
        setContentView(v);
    }

    public int getClickCount() {
        return clickCount;
    }
}
