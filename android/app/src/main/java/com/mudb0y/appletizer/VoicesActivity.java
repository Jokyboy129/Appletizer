package com.mudb0y.appletizer;

import android.Manifest;
import android.app.Activity;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Bundle;
import android.text.SpannableStringBuilder;
import android.text.Spanned;
import android.text.style.RelativeSizeSpan;
import android.text.style.StyleSpan;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.BaseAdapter;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.ListView;
import android.widget.Switch;

import java.text.Collator;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Main screen: an optional crash-report button, followed by one button per
 * language that opens its voice list.
 */
public class VoicesActivity extends Activity {
    private VoiceStore store;
    private final List<String> orderedLanguages = new ArrayList<>();
    private ListView list;
    private LanguageAdapter adapter;
    private Switch rulesSwitch;
    private final Runnable refresh = () -> runOnUiThread(this::updateVisibleRows);
    /** Read once per visit, not on every download tick. */
    private boolean crashed;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        store = VoiceStore.get(this);

        list = new ListView(this);
        list.setDivider(null);
        list.setDividerHeight(0);
        list.setItemsCanFocus(true);
        int pad = dp(8);
        list.setPadding(pad, pad, pad, pad);
        list.setClipToPadding(false);

        FrameLayout header = new FrameLayout(this);
        int h = dp(4);
        int v = dp(3);
        header.setPadding(h, v, h, v);

        rulesSwitch = new Switch(this);
        rulesSwitch.setAllCaps(false);
        rulesSwitch.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        rulesSwitch.setMinHeight(dp(58));
        int bh = dp(16);
        int bv = dp(12);
        rulesSwitch.setPadding(bh, bv, bh, bv);
        rulesSwitch.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        rulesSwitch.setSwitchPadding(dp(12));
        rulesSwitch.setLayoutParams(new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));
        String rulesTitle = getString(R.string.apple_rules_title);
        String rulesSummary = getString(R.string.apple_rules_summary);
        SpannableStringBuilder rulesLabel = new SpannableStringBuilder();
        rulesLabel.append(rulesTitle);
        rulesLabel.setSpan(new StyleSpan(Typeface.BOLD), 0, rulesTitle.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        int subStart = rulesLabel.length();
        rulesLabel.append('\n').append(rulesSummary);
        rulesLabel.setSpan(new RelativeSizeSpan(0.84f), subStart, rulesLabel.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        rulesSwitch.setText(rulesLabel);
        rulesSwitch.setChecked(store.useAppleRules());
        rulesSwitch.setOnCheckedChangeListener((buttonView, isChecked) -> store.setUseAppleRules(isChecked));
        header.addView(rulesSwitch);
        list.addHeaderView(header, null, false);

        adapter = new LanguageAdapter();
        list.setAdapter(adapter);
        setContentView(list);

        buildLanguageOrder();
        fill();

        if (Build.VERSION.SDK_INT >= 33
                && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[] {Manifest.permission.POST_NOTIFICATIONS}, 1);
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        DownloadService.addListener(refresh);
        crashed = CrashReports.count(this) > 0;
        if (rulesSwitch != null && rulesSwitch.isChecked() != store.useAppleRules()) {
            rulesSwitch.setChecked(store.useAppleRules());
        }
        buildLanguageOrder();
        fill();
    }

    @Override
    protected void onPause() {
        DownloadService.removeListener(refresh);
        super.onPause();
    }

    private void buildLanguageOrder() {
        orderedLanguages.clear();
        List<String> all = new ArrayList<>(store.languages());
        Locale sys = Locale.getDefault();
        String sysLang = VoiceStore.iso3Language(sys.getLanguage());
        String sysCountry = VoiceStore.iso3Country(sys.getCountry());

        String pinned = null;
        for (String lang : all) {
            Locale loc = Locale.forLanguageTag(lang);
            if (VoiceStore.iso3Language(loc.getLanguage()).equals(sysLang)
                    && !sysCountry.isEmpty()
                    && VoiceStore.iso3Country(loc.getCountry()).equals(sysCountry)) {
                pinned = lang;
                break;
            }
        }
        if (pinned == null && !sysLang.isEmpty()) {
            Object[] m = store.match(sys.getLanguage(), sys.getCountry());
            if (m != null) pinned = (String) m[0];
        }

        Collator collator = Collator.getInstance();
        all.sort((a, b) -> collator.compare(languageName(a), languageName(b)));
        if (pinned != null && all.remove(pinned)) {
            orderedLanguages.add(pinned);
        }
        orderedLanguages.addAll(all);
    }

    private void fill() {
        adapter.notifyDataSetChanged();
    }

    private void updateVisibleRows() {
        if (list == null) return;
        for (int i = 0; i < list.getChildCount(); i++) {
            View child = list.getChildAt(i);
            Object tag = child.getTag();
            if (child instanceof FrameLayout && tag instanceof String) {
                View first = ((FrameLayout) child).getChildAt(0);
                if (first instanceof Button) {
                    bindLanguageRow((Button) first, (String) tag);
                }
            }
        }
    }

    private void bindLanguageRow(Button btn, String lang) {
        List<VoiceStore.Voice> voices = store.voices(lang);
        int ready = 0;
        for (VoiceStore.Voice voice : voices) {
            if (voice.installed()) ready++;
        }
        VoiceStore.Voice def = store.best(lang);
        String title = languageName(lang);
        String sub = def == null
                ? getString(R.string.language_summary_none, ready, voices.size())
                : getString(R.string.language_summary, voiceFullTitle(def), ready, voices.size());

        SpannableStringBuilder label = new SpannableStringBuilder();
        label.append(title);
        label.setSpan(new StyleSpan(Typeface.BOLD), 0, title.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        int subStart = label.length();
        label.append('\n').append(sub);
        label.setSpan(new RelativeSizeSpan(0.84f), subStart, label.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);

        if (!label.toString().contentEquals(btn.getText())) {
            btn.setText(label);
        }
        btn.setOnClickListener(v -> {
            Intent in = new Intent(VoicesActivity.this, LanguageVoicesActivity.class);
            in.putExtra(LanguageVoicesActivity.EXTRA_LANGUAGE, lang);
            startActivity(in);
        });
    }

    static String languageName(String lang) {
        return Locale.forLanguageTag(lang).getDisplayName();
    }

    static int footprintLabel(String footprint) {
        if ("siri".equals(footprint)) return R.string.footprint_siri;
        if ("premium".equals(footprint)) return R.string.footprint_premium;
        if ("enhanced".equals(footprint)) return R.string.footprint_enhanced;
        return R.string.footprint_compact;
    }

    String voiceFullTitle(VoiceStore.Voice v) {
        if (v.gen == VoiceStore.KONA || v.gen == VoiceStore.GRYPHON || v.gen == VoiceStore.MACINTALK) {
            return getString(R.string.voice_title_kona, v.name, getString(v.gen.era));
        }
        return getString(R.string.voice_title, v.name, getString(v.gen.era),
                getString(footprintLabel(v.footprint)));
    }

    private int dp(int v) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    private final class LanguageAdapter extends BaseAdapter {
        @Override
        public boolean hasStableIds() {
            return true;
        }

        @Override
        public int getCount() {
            return orderedLanguages.size() + (crashed ? 1 : 0);
        }

        @Override
        public Object getItem(int position) {
            if (crashed && position == 0) return "crash";
            return orderedLanguages.get(position - (crashed ? 1 : 0));
        }

        @Override
        public long getItemId(int position) {
            if (crashed && position == 0) return -1L;
            String lang = orderedLanguages.get(position - (crashed ? 1 : 0));
            return lang.hashCode() & 0xFFFFFFFFL;
        }

        @Override
        public View getView(int position, View convertView, ViewGroup parent) {
            FrameLayout box;
            Button btn;
            if (convertView instanceof FrameLayout) {
                box = (FrameLayout) convertView;
                btn = (Button) box.getChildAt(0);
            } else {
                box = new FrameLayout(VoicesActivity.this);
                int h = dp(4);
                int v = dp(3);
                box.setPadding(h, v, h, v);

                btn = new Button(VoicesActivity.this);
                btn.setAllCaps(false);
                btn.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
                btn.setMinHeight(dp(58));
                int bh = dp(16);
                int bv = dp(12);
                btn.setPadding(bh, bv, bh, bv);
                btn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
                btn.setLayoutParams(new FrameLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT));
                box.addView(btn);
            }

            if (crashed && position == 0) {
                box.setTag(null);
                btn.setText(R.string.crash_row);
                btn.setOnClickListener(v -> startActivity(new Intent(VoicesActivity.this, CrashReportActivity.class)));
                return box;
            }

            String lang = orderedLanguages.get(position - (crashed ? 1 : 0));
            box.setTag(lang);
            bindLanguageRow(btn, lang);
            return box;
        }
    }
}
