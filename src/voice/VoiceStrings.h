#pragma once
// AbleVoice user-interface text in English and Korean.
//
// AbleVoice uses the same embedded UI font as AbleAEC (resources/fonts/AbleAECUiKR-*.ttf), which only
// contains the characters used in the UI. After adding or changing Korean text here, run
//     python3 tools/make_ui_font.py
// (CI runs `tools/make_ui_font.py --check`). This file must stay UTF-8.

#include <juce_core/juce_core.h>

namespace vui
{
enum class Lang { en = 0, ko = 1 };

enum class Str
{
    subtitle,
    knobSens, knobReduction, knobLookahead,
    learn, resetVoice, bypass,
    stEmpty, stLearning, stConverged, stRelearning, stLocked, stLockedEmpty,
    lblProgress, lblLearned, lblMatch, lblRelearns, unitTimes, unitSec,
    nowQuiet, nowMe, nowOther, nowNotReady, nowOff,
    scNone, scIdle, scPlaying,
    meterIn, meterCut, lblLatency,
    tipSens, tipReduction, tipLookahead, tipLearn, tipReset, tipBypass, tipLanguage,
    resetTitle, resetText, resetOk, cancel,
    count
};

struct Entry { const char* en; const char* ko; };

inline const Entry& entry (Str s)
{
    static const Entry table[] = {
        { "Own-voice filter  |  put it after AbleAEC", "내 목소리 필터  |  AbleAEC 뒤에 넣으세요" },
        { "Sensitivity", "민감도" },
        { "Reduction", "줄이는 양" },
        { "Lookahead", "미리 듣기" },
        { "Learning", "학습" },
        { "Reset Voice", "목소리 초기화" },
        { "Off", "끄기" },
        { "Waiting for your voice", "목소리를 기다리는 중" },
        { "Learning your voice", "목소리 학습 중" },
        { "Learned", "학습 완료" },
        { "Your voice changed: learning again", "목소리가 달라져 다시 학습 중" },
        { "Learning off (voice locked)", "학습 꺼짐 (목소리 고정)" },
        { "Learning off, no voice learned yet", "학습 꺼짐, 아직 배운 목소리 없음" },
        { "Progress", "진행" },
        { "Voice heard", "들은 목소리" },
        { "Match", "일치도" },
        { "Relearned", "재학습" },
        { "times", "회" },
        { "s", "초" },
        { "Quiet", "조용함" },
        { "Your voice", "내 목소리" },
        { "Other sound: turned down", "다른 소리: 줄이는 중" },
        { "Starts filtering after ~6 s of your voice", "목소리 6초쯤 들은 뒤부터 걸러요" },
        { "Off: everything passes", "꺼짐: 그대로 통과" },
        { "Sidechain: not connected (optional)", "사이드체인: 연결 안 됨 (선택)" },
        { "Sidechain: connected", "사이드체인: 연결됨" },
        { "Sidechain: speaker playing, not learning", "사이드체인: 스피커 소리 중, 학습 안 함" },
        { "Input", "입력" },
        { "Cut", "줄임" },
        { "Latency", "지연" },
        { "How strict the filter is. Higher treats more sound as \"not you\" (removes more, but may cut your own voice "
          "more often). Lower keeps more of everything.",
          "얼마나 엄격하게 거를지. 높이면 더 많은 소리를 \"내가 아님\"으로 보고 줄입니다(더 많이 지우지만 내 목소리도 가끔 줄일 수 "
          "있음). 낮추면 더 많이 통과시킵니다." },
        { "How far sound that is not your voice is turned down. 40 dB is nearly silent.",
          "내 목소리가 아닌 소리를 얼마나 줄일지. 40 dB면 거의 안 들립니다." },
        { "Delays the sound so the filter has decided before a voice is heard. Without it the first ~0.3 s of another "
          "voice passes. Adds this much latency (the host compensates for it when recording). 0 for live monitoring.",
          "소리를 조금 늦춰서, 목소리가 들리기 전에 판단을 끝냅니다. 0이면 다른 목소리의 처음 0.3초쯤이 통과합니다. 이만큼 지연이 "
          "늘어납니다(녹음할 때는 호스트가 맞춰 줌). 들으면서 노래할 때는 0으로." },
        { "On: learns your voice from what comes in (mostly your voice after AbleAEC), stops by itself when done, and "
          "learns again by itself if your voice changes (another mic or room). Off: the learned voice is locked and "
          "never changes.",
          "켜짐: 들어오는 소리(AbleAEC 뒤에서는 대부분 내 목소리)로 목소리를 배우고, 다 배우면 스스로 멈추고, 목소리가 달라지면"
          "(마이크·방이 바뀌면) 스스로 다시 배웁니다. 꺼짐: 배운 목소리를 고정하고 더 이상 바꾸지 않습니다." },
        { "Forget the learned voice and start again.", "배운 목소리를 지우고 처음부터 다시 배웁니다." },
        { "Pass everything through unchanged (it keeps listening, so switching back on is instant).",
          "아무것도 줄이지 않고 통과시킵니다(듣기는 계속해서 다시 켜면 바로 동작)." },
        { "Interface language", "화면 언어" },
        { "Reset voice?", "목소리를 초기화할까요?" },
        { "The learned voice is deleted and learning starts again from your next words.",
          "배운 목소리를 지우고, 다음에 말하는 소리부터 다시 배웁니다." },
        { "Reset", "초기화" },
        { "Cancel", "취소" },
    };
    static_assert (sizeof (table) / sizeof (table[0]) == (size_t) Str::count, "one entry per string");
    return table[(size_t) s];
}

inline juce::String text (Str s, Lang l)
{
    const auto& e = entry (s);
    return juce::String::fromUTF8 (l == Lang::ko ? e.ko : e.en);
}
} // namespace vui
