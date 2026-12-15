#include <unigui/core/session_axis.h>
#include <unigui/widgets/timeseries_chart.h>

#include <imgui.h>
#include <implot.h>
#include <implot_internal.h> // ImPlotItem::Show — inject a legend click from the test

#include <gtest/gtest.h>
#include <deque>
#include <memory>
#include <utility>
#include <vector>

using namespace unigui;

// These exercise only the data path (AddSeries / SetSeriesData / decimation),
// which touch no ImGui/ImPlot state — so no GL context or frame is needed.

TEST(TimeSeriesChartTest, SetSeriesData_StoresPoints) {
    TimeSeriesChart c("ts");
    c.SetSlidingWindow(0); // no trim
    const int id = c.AddSeries({});
    std::vector<double> xs, ys;
    for (int i = 0; i < 50; ++i) {
        xs.push_back(i);
        ys.push_back(i * 0.5);
    }
    c.SetSeriesData(id, xs, ys);
    EXPECT_EQ(c.GetSeriesPointCount(id), 50);
    EXPECT_EQ(c.GetSeriesPointCount(9999), -1); // unknown series
}

TEST(TimeSeriesChartTest, MaxRenderPoints_DecimatesLargeSeries) {
    TimeSeriesChart c("ts2");
    c.SetSlidingWindow(0);
    c.SetMaxRenderPoints(200);
    const int id = c.AddSeries({});
    std::vector<double> xs(10000), ys(10000);
    for (int i = 0; i < 10000; ++i) {
        xs[i] = i;
        ys[i] = (i % 50) - 25; // sawtooth
    }
    c.SetSeriesData(id, xs, ys);
    // Decimated down to ~the cap (LTTB returns exactly the threshold).
    EXPECT_LE(c.GetSeriesPointCount(id), 200);
    EXPECT_GT(c.GetSeriesPointCount(id), 0);
}

TEST(TimeSeriesChartTest, MaxRenderPoints_Zero_KeepsAll) {
    TimeSeriesChart c("ts3");
    c.SetSlidingWindow(0);
    c.SetMaxRenderPoints(0); // disabled
    const int id = c.AddSeries({});
    std::vector<double> xs(2000), ys(2000);
    for (int i = 0; i < 2000; ++i) {
        xs[i] = i;
        ys[i] = i;
    }
    c.SetSeriesData(id, xs, ys);
    EXPECT_EQ(c.GetSeriesPointCount(id), 2000);
}

TEST(TimeSeriesChartTest, UpsertPoint_UpdatesInPlaceElseAppends) {
    TimeSeriesChart c("ts_up");
    c.SetSlidingWindow(100); // ample window (0 would mean "keep none" on the append path)
    const int id = c.AddSeries({});

    // First upsert at t=100 appends.
    c.UpsertPoint(id, 1.0f, 100.0);
    EXPECT_EQ(c.GetSeriesPointCount(id), 1);

    // Re-upsert at the same timestamp updates in place — no growth.
    c.UpsertPoint(id, 2.0f, 100.0);
    c.UpsertPoint(id, 3.0f, 100.0);
    EXPECT_EQ(c.GetSeriesPointCount(id), 1);

    // A new timestamp appends.
    c.UpsertPoint(id, 5.0f, 101.0);
    EXPECT_EQ(c.GetSeriesPointCount(id), 2);

    // Unknown series id is a no-op (no crash).
    c.UpsertPoint(9999, 1.0f, 1.0);
}

TEST(TimeSeriesChartTest, UpsertPoint_RespectsSlidingWindowOnAppend) {
    TimeSeriesChart c("ts_up2");
    c.SetSlidingWindow(3);
    const int id = c.AddSeries({});
    for (int i = 0; i < 10; ++i)
        c.UpsertPoint(id, static_cast<float>(i), static_cast<double>(i));
    EXPECT_EQ(c.GetSeriesPointCount(id), 3); // trimmed to window
}

TEST(TimeSeriesChartTest, SetSessionAxis_DoesNotCrashAndAcceptsFormatter) {
    // The formatter is pure (delegates to SessionAxis::FormatAxis); installing it
    // must not require a GL context. We can at least confirm the wiring compiles
    // and runs, and that SessionAxis itself maps an axis position to "HH:MM".
    TimeSeriesChart c("ts_sa");
    const int id = c.AddSeries({});
    SessionAxis axis = SessionAxis::AShareFutures();
    EXPECT_NO_THROW(c.SetSessionAxis(axis));
    // Plot session-axis coordinates: 0 → session open 09:30.
    c.AppendSample(id, axis.ToAxis(9 * 3600 + 30 * 60), 1.0f);
    EXPECT_EQ(axis.FormatAxis(0.0), "09:30");
}

// ── Y 轴边距算术(2026-07-24 修正:按【数据跨度 span】外扩,不按【绝对值】)──────────
// 纯算术,不需要 ImPlot 帧。旧口径 [min·0.95, max·1.05] 对偏移数据(比价 ~7000 波动 ~60)
// 会按值的 5% 外扩(±350)压平信号;改为 ±r×span,与波动成比例。全平兜底 [±1] 防零高度。
TEST(TimeSeriesChartTest, PadRange_PositiveData_SpanRelative) {
    auto [lo, hi] = TimeSeriesChart::PadRange(100.0, 200.0, 0.05);
    EXPECT_DOUBLE_EQ(lo, 95.0);    // 100 − 0.05×(200−100)
    EXPECT_DOUBLE_EQ(hi, 205.0);   // 200 + 0.05×100
}
TEST(TimeSeriesChartTest, PadRange_OffsetSmallSwing_StaysTight) {
    // 回归本次 AA 比价 bug:~6900 附近波动 60,旧口径会扩成 ~6555..7308(span≈753);
    // 新口径只扩 ±3 → 走势清晰可见,ImPlot 细刻度。
    auto [lo, hi] = TimeSeriesChart::PadRange(6900.0, 6960.0, 0.05);
    EXPECT_DOUBLE_EQ(lo, 6897.0);
    EXPECT_DOUBLE_EQ(hi, 6963.0);
    EXPECT_LT(hi - lo, 70.0);      // 跨度受控(旧口径会 >750)
}
TEST(TimeSeriesChartTest, PadRange_NegativeData_PadsOutward) {
    auto [lo, hi] = TimeSeriesChart::PadRange(-200.0, -100.0, 0.05);
    EXPECT_DOUBLE_EQ(lo, -205.0);  // 向外(下)扩 ±span×r
    EXPECT_DOUBLE_EQ(hi, -95.0);
}
TEST(TimeSeriesChartTest, PadRange_CrossZero_PadsBothSides) {
    auto [lo, hi] = TimeSeriesChart::PadRange(-100.0, 200.0, 0.05);
    EXPECT_DOUBLE_EQ(lo, -115.0);  // span=300 → pad=15,两侧对称外扩
    EXPECT_DOUBLE_EQ(hi, 215.0);
}
TEST(TimeSeriesChartTest, PadRange_FlatAtZero_NeverDegenerate) {
    auto [lo, hi] = TimeSeriesChart::PadRange(0.0, 0.0, 0.05);
    EXPECT_LT(lo, hi);             // 轴绝不允许塌成零高度
    EXPECT_DOUBLE_EQ(lo, -1.0);
    EXPECT_DOUBLE_EQ(hi, 1.0);
}
TEST(TimeSeriesChartTest, PadRange_FlatNonZero_StillHasSpan) {
    auto [lo, hi] = TimeSeriesChart::PadRange(100.0, 100.0, 0.05);
    EXPECT_LT(lo, hi);             // span=0 → ±1 兜底,不塌缩
    EXPECT_DOUBLE_EQ(lo, 99.0);
    EXPECT_DOUBLE_EQ(hi, 101.0);
}

// ── [YSPANLOCK-20260810] 固定纵轴 = 高度钉死,平移允许、缩放不允许 ─────────────
//
// 交易员原话:「固定就是固定,就不能缩放了,不固定的时候才允许缩放」。
// 上一版只把量程下发了一次就撒手,ImPlot 的滚轮缩放照样改高度 —— 于是「固定纵轴」
// 勾着,高度却能被一次误触改掉,而那个高度正是她用来横向比较波动幅度的尺子。
//
// 实现是「按结果纠偏」:平移只改中心不改跨度(不触发),缩放改了跨度就按当前中心拉回。
// 下面钉的就是这条纯函数。

TEST(TimeSeriesChartTest, RestoreSpan_PanOnly_IsNotTouched) {
    // 平移:跨度仍是 50,中心从 100 挪到 130 —— 必须原样放行(返回值恒等)。
    auto [lo, hi] = TimeSeriesChart::RestoreSpan(105.0, 155.0, 50.0);
    EXPECT_DOUBLE_EQ(lo, 105.0);
    EXPECT_DOUBLE_EQ(hi, 155.0);
}

TEST(TimeSeriesChartTest, RestoreSpan_ZoomIn_SnapsBackKeepingCentre) {
    // 放大到跨度 20(中心 130) → 拉回跨度 50,中心不动。
    auto [lo, hi] = TimeSeriesChart::RestoreSpan(120.0, 140.0, 50.0);
    EXPECT_DOUBLE_EQ(lo, 105.0);
    EXPECT_DOUBLE_EQ(hi, 155.0);
    EXPECT_DOUBLE_EQ(hi - lo, 50.0);
}

TEST(TimeSeriesChartTest, RestoreSpan_ZoomOut_SnapsBackKeepingCentre) {
    auto [lo, hi] = TimeSeriesChart::RestoreSpan(0.0, 260.0, 50.0);
    EXPECT_DOUBLE_EQ((lo + hi) * 0.5, 130.0);
    EXPECT_DOUBLE_EQ(hi - lo, 50.0);
}

TEST(TimeSeriesChartTest, RestoreSpan_Disabled_IsIdentity) {
    // span<=0 = 未启用固定 → 必须恒等,否则「不固定」时会被反向锁死。
    auto [lo, hi] = TimeSeriesChart::RestoreSpan(10.0, 99.0, 0.0);
    EXPECT_DOUBLE_EQ(lo, 10.0);
    EXPECT_DOUBLE_EQ(hi, 99.0);
    auto [lo2, hi2] = TimeSeriesChart::RestoreSpan(10.0, 99.0, -5.0);
    EXPECT_DOUBLE_EQ(lo2, 10.0);
    EXPECT_DOUBLE_EQ(hi2, 99.0);
}

TEST(TimeSeriesChartTest, RestoreSpan_DegenerateRange_IsIdentity) {
    // 首帧/塌缩量程(hi<=lo):没有可用的中心,别硬造一个,交给上层的定心逻辑。
    auto [lo, hi] = TimeSeriesChart::RestoreSpan(50.0, 50.0, 20.0);
    EXPECT_DOUBLE_EQ(lo, 50.0);
    EXPECT_DOUBLE_EQ(hi, 50.0);
}

TEST(TimeSeriesChartTest, RestoreSpan_ToleranceIsRelative_CatchesLargeMagnitudeZoom) {
    // ★ 容差按 span 相对取。AA 比价量纲 ~7000,固定高度 50;
    //   放大到 49.9 只差 0.1 —— 绝对 epsilon(比如 1e-6 之于 7000)会把它当噪声放过去,
    //   于是大量纲下「固定」又悄悄失效。这条就是钉这个。
    auto [lo, hi] = TimeSeriesChart::RestoreSpan(6975.05, 7024.95, 50.0);
    EXPECT_DOUBLE_EQ(hi - lo, 50.0);
    EXPECT_DOUBLE_EQ((lo + hi) * 0.5, 7000.0);
    // 反向:真正等于 span 的必须恒等,不能每帧都"纠偏"造成抖动。
    auto [lo2, hi2] = TimeSeriesChart::RestoreSpan(6975.0, 7025.0, 50.0);
    EXPECT_DOUBLE_EQ(lo2, 6975.0);
    EXPECT_DOUBLE_EQ(hi2, 7025.0);
}

// ── Span-lock render-path tests (headless ImGui + ImPlot frames) ─────────────────
// RestoreSpan is pure math, but the *integration* is what traders feel: the chart must
// observe the user's zoom from ImPlot, restore the span on the NEXT frame, and let a
// pure pan (span unchanged) pass through untouched. Zoom/pan are injected through
// ImPlot::SetNextAxesLimits — the same knob ImPlot's wheel-zoom turns internally.

namespace {
class SpanLockFrameTest : public ::testing::Test {
protected:
    void SetUp() override {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImPlot::CreateContext();
        ImGui::GetIO().DisplaySize = ImVec2(800, 600);
        ImGui::GetIO().Fonts->Build();
        chart_ = std::make_unique<TimeSeriesChart>("spanlock");
        const int id = chart_->AddSeries({});
        std::vector<double> xs, ys;
        for (int i = 0; i < 20; ++i) {
            xs.push_back(i);
            ys.push_back(i * 5.0); // data spans [0, 95]
        }
        chart_->SetSeriesData(id, xs, ys);
        chart_->SetYAxisRange(0.0, 100.0);
        chart_->SetYAxisSpanLock(50.0);
    }
    void TearDown() override {
        chart_.reset();
        ImPlot::DestroyContext();
        ImGui::DestroyContext();
    }

    // Render one full frame. `lo/hi` (non-null) injects Y limits for the NEXT plot —
    // the equivalent of the user wheel-zooming between frames.
    void Frame(const double* lo = nullptr, const double* hi = nullptr) {
        if (lo && hi)
            ImPlot::SetNextAxesLimits(0.0, 19.0, *lo, *hi, ImGuiCond_Always);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(800, 600));
        ImGui::Begin("host");
        chart_->Render();
        ImGui::End();
        ImGui::Render();
    }

    std::pair<double, double> Seen() const { return chart_->GetYAxisRange(); }

    std::unique_ptr<TimeSeriesChart> chart_;
};
} // namespace

TEST_F(SpanLockFrameTest, InitialManualRange_IsCorrectedToTheLockedSpan) {
    // The manual range [0,100] has span 100 ≠ lock 50: frame 1 applies it as requested,
    // the lock notices and schedules the correction; frame 2 lands on [25,75] (centre
    // kept) and stays there — the height the caller demanded from then on.
    Frame();
    auto s = Seen();
    EXPECT_DOUBLE_EQ(s.first, 0.0);
    EXPECT_DOUBLE_EQ(s.second, 100.0);
    Frame();
    s = Seen();
    EXPECT_DOUBLE_EQ(s.first, 25.0);
    EXPECT_DOUBLE_EQ(s.second, 75.0);
    EXPECT_DOUBLE_EQ(s.second - s.first, 50.0);
}

TEST_F(SpanLockFrameTest, WheelZoom_SnapsBackNextFrameKeepingCentre) {
    Frame();
    Frame(); // settle on [25,75]
    // User wheel-zooms into [35,75] — span 40, centre 55. The lock allows the one-frame
    // bounce (the user sees the zoom), then restores the height around the new centre.
    const double zlo = 35.0, zhi = 75.0;
    Frame(&zlo, &zhi);
    auto s = Seen();
    EXPECT_DOUBLE_EQ(s.first, 35.0);
    EXPECT_DOUBLE_EQ(s.second, 75.0);
    Frame();
    s = Seen();
    EXPECT_DOUBLE_EQ(s.first, 30.0);  // centre 55 kept: 55 ± 25
    EXPECT_DOUBLE_EQ(s.second, 80.0);
    EXPECT_DOUBLE_EQ(s.second - s.first, 50.0);
}

TEST_F(SpanLockFrameTest, PurePan_PassesThroughWithoutReimposing) {
    Frame();
    Frame(); // settle on [25,75]
    // Pan only moves the centre (span still 50) — must pass through untouched, AND the
    // chart must not re-impose anything on the following frame.
    const double plo = 45.0, phi = 95.0;
    Frame(&plo, &phi);
    auto s = Seen();
    EXPECT_DOUBLE_EQ(s.first, 45.0);
    EXPECT_DOUBLE_EQ(s.second, 95.0);
    Frame();
    s = Seen();
    EXPECT_DOUBLE_EQ(s.first, 45.0);
    EXPECT_DOUBLE_EQ(s.second, 95.0);
}

TEST_F(SpanLockFrameTest, XTickSpacing_RendersWithoutCrash) {
    // Frame smoke for the X tick path: a fixed X range + a tick step must survive two
    // frames (frame 2 derives the ticks from the visible window cached on frame 1).
    chart_->SetXAxisRange(0.0, 20.0);
    chart_->SetXAxisTickSpacing(2.0);
    Frame();
    Frame();
}

TEST_F(SpanLockFrameTest, XSessionTicks_RenderWithoutCrash) {
    // Frame smoke for the session-aligned path (intraday axis + boundaries).
    chart_->SetSessionAxis(SessionAxis::AShareFutures());
    chart_->SetXAxisRange(0.0, 14400.0);
    chart_->SetXAxisTickSpacing(1800.0);
    chart_->SetXAxisSessionTicks(true);
    Frame();
    Frame();
}

// ── Legend-hidden series: Y auto-fit + latest-values readout (headless frames) ────
// A trader hides an outlier through the legend to read the lines that are left — the
// axis must rescale to what is on screen instead of staying stretched by a line nobody
// can see, and the readout must stop quoting it. Hiding is injected exactly the way a
// legend click does it (ImPlot: item->Show = !item->Show), between frames. The widget
// reads the legend state back after each plot call, so every assertion comes two frames
// after the toggle: one to read, one to apply.

namespace {

class VisibleFitFrameTest : public ::testing::Test {
protected:
    void SetUp() override {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImPlot::CreateContext();
        ImGui::GetIO().DisplaySize = ImVec2(800, 600);
        ImGui::GetIO().Fonts->Build();
        chart_ = std::make_unique<TimeSeriesChart>("visiblefit");
        chart_->SetXAxisRange(0.0, 20.0); // fixed X window: every point counts for the fit
        a_ = AddLine("A", 0.0);           // 0, 1, …, 10
        b_ = AddLine("B", 1000.0);        // 1000, 1001, …, 1010
    }
    void TearDown() override {
        chart_.reset();
        ImPlot::DestroyContext();
        ImGui::DestroyContext();
    }

    void Frame() {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(800, 600));
        ImGui::Begin("host");
        chart_->Render();
        ImGui::End();
        ImGui::Render();
    }

    // Legend click on `item` (plot items in creation order: A = 0, B = 1).
    void ShowItem(int item, bool shown) {
        ImPlotContext* ctx = ImPlot::GetCurrentContext();
        for (int n = 0; n < ctx->Plots.GetMapSize(); ++n) {
            ImPlotPlot* plot = ctx->Plots.TryGetMapData(n);
            if (!plot)
                continue;
            ImPlotItem* it = plot->Items.GetItemByIndex(item);
            if (it && it->ID != 0) {
                it->Show = shown;
                return;
            }
        }
        FAIL() << "plot item " << item << " not found";
    }

    std::pair<double, double> Seen() const { return chart_->GetYAxisRange(); }

    std::unique_ptr<TimeSeriesChart> chart_;
    int a_ = -1;
    int b_ = -1;

private:
    int AddLine(const char* label, double base) {
        TimeSeriesDef def;
        def.label = label;
        const int id = chart_->AddSeries(def);
        std::vector<double> xs, ys;
        for (int i = 0; i <= 10; ++i) {
            xs.push_back(i);
            ys.push_back(base + i);
        }
        chart_->SetSeriesData(id, xs, ys);
        return id;
    }
};
} // namespace

TEST_F(VisibleFitFrameTest, HiddenSeries_IsLeftOutOfThePaddedFit) {
    Frame();
    Frame();
    // Both lines on screen: [0, 1010] padded by 5% of the span.
    auto s = Seen();
    EXPECT_NEAR(s.first, -50.5, 1e-9);
    EXPECT_NEAR(s.second, 1060.5, 1e-9);
    // Hide the high line: the axis rescales to A alone.
    ShowItem(1, false);
    Frame();
    Frame();
    s = Seen();
    EXPECT_NEAR(s.first, -0.5, 1e-9);
    EXPECT_NEAR(s.second, 10.5, 1e-9);
    // Show it again: back to the combined range.
    ShowItem(1, true);
    Frame();
    Frame();
    s = Seen();
    EXPECT_NEAR(s.first, -50.5, 1e-9);
    EXPECT_NEAR(s.second, 1060.5, 1e-9);
}

TEST_F(VisibleFitFrameTest, HiddenSeries_IsLeftOutOfTheMinSpanFit) {
    chart_->SetYAxisMinSpan(2000.0); // both cases sit under the floor → centred on the data
    Frame();
    Frame();
    auto s = Seen();
    EXPECT_NEAR(s.first, -495.0, 1e-9); // centre 505
    EXPECT_NEAR(s.second, 1505.0, 1e-9);
    ShowItem(1, false);
    Frame();
    Frame();
    s = Seen();
    EXPECT_NEAR(s.first, -995.0, 1e-9); // centre 5 — B no longer pulls the centre up
    EXPECT_NEAR(s.second, 1005.0, 1e-9);
}

TEST_F(VisibleFitFrameTest, AllHidden_HoldsTheRangeTheUserWasLookingAt) {
    Frame();
    Frame();
    // First only B goes: the axis tightens to A alone.
    ShowItem(1, false);
    Frame();
    Frame();
    const auto before = Seen();
    EXPECT_NEAR(before.second, 10.5, 1e-9);
    // Then A as well — nothing left to fit: keep the last range rather than snap to
    // ImPlot's empty auto-fit (and not drift back to the combined one either).
    ShowItem(0, false);
    Frame();
    Frame();
    EXPECT_NEAR(Seen().first, before.first, 1e-9);
    EXPECT_NEAR(Seen().second, before.second, 1e-9);
}

TEST_F(VisibleFitFrameTest, HiddenRefLine_IsLeftOutOfTheFit) {
    chart_->AddRefLine("alarm", 5000.0, IM_COL32(255, 80, 80, 255)); // plot item 2
    Frame();
    Frame();
    // A shown reference line (threshold) takes part in the fit, as before.
    auto s = Seen();
    EXPECT_NEAR(s.first, -250.0, 1e-9); // [0, 5000] padded by 5% of the span (250)
    EXPECT_NEAR(s.second, 5250.0, 1e-9);
    ShowItem(2, false);
    Frame();
    Frame();
    s = Seen();
    EXPECT_NEAR(s.first, -50.5, 1e-9); // back to the two series alone
    EXPECT_NEAR(s.second, 1060.5, 1e-9);
}

TEST_F(VisibleFitFrameTest, LatestValues_ListVisibleSeriesOnly) {
    chart_->SetLatestValuesEnabled(true);
    Frame();
    Frame();
    auto rows = chart_->GetLatestValues();
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].label, "A");
    EXPECT_TRUE(rows[0].hasValue);
    EXPECT_DOUBLE_EQ(rows[0].value, 10.0);
    EXPECT_EQ(rows[1].label, "B");
    EXPECT_TRUE(rows[1].hasValue);
    EXPECT_DOUBLE_EQ(rows[1].value, 1010.0);
    // A hidden line is not quoted.
    ShowItem(1, false);
    Frame();
    Frame();
    rows = chart_->GetLatestValues();
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].label, "A");
    // A series that ran out of points still gets a row, flagged "no value" ("--").
    chart_->SetSeriesData(a_, {}, {});
    Frame();
    rows = chart_->GetLatestValues();
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].label, "A");
    EXPECT_FALSE(rows[0].hasValue);
}

TEST_F(VisibleFitFrameTest, LatestValues_OffByDefault_NoRowsAndNoEffectOnFit) {
    Frame();
    Frame();
    EXPECT_TRUE(chart_->GetLatestValues().empty());
    chart_->SetLatestValuesEnabled(true);
    chart_->SetLatestValueFormatter(
        [](double v) { return std::to_string(static_cast<long long>(v)) + "bp"; });
    Frame();
    const auto rows = chart_->GetLatestValues();
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_DOUBLE_EQ(rows[0].value, 10.0);
    EXPECT_NEAR(Seen().first, -50.5, 1e-9);
}

// ── Series styling (headless frames) ──────────────────────────────────────────
// `TimeSeriesDef::styled` draws the line in the stored colour / width. Unstyled series
// keep ImPlot's automatic colour — the only colour any series had between the ImPlot
// v1.0 migration and 2026-12-14, when the stored colour stopped being drawn. Items are
// read back after the frame, once the plot's item pool has them.
namespace {

class SeriesStyleTest : public ::testing::Test {
protected:
    void SetUp() override {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImPlot::CreateContext();
        ImGui::GetIO().DisplaySize = ImVec2(800, 600);
        ImGui::GetIO().Fonts->Build();
        chart_ = std::make_unique<TimeSeriesChart>("seriesstyle");
        chart_->SetXAxisRange(0.0, 20.0);
        chart_->SetLatestValuesEnabled(true);
    }
    void TearDown() override {
        chart_.reset();
        ImPlot::DestroyContext();
        ImGui::DestroyContext();
    }

    void Frame() {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(800, 600));
        ImGui::Begin("host");
        chart_->Render();
        ImGui::End();
        ImGui::Render();
    }

    int AddLine(const char* label, ImU32 color, bool styled) {
        TimeSeriesDef def;
        def.label = label;
        def.color = color;
        def.styled = styled;
        const int id = chart_->AddSeries(def);
        std::vector<double> xs, ys;
        for (int i = 0; i <= 10; ++i) {
            xs.push_back(i);
            ys.push_back(i);
        }
        chart_->SetSeriesData(id, xs, ys);
        return id;
    }

    /// The colour ImPlot recorded for the n-th plot item. Items are created in plot
    /// order (A = 0, B = 1, …); 0 = no such item. Looked up by index, not by label:
    /// the label lookup goes through ImGui::GetID and needs the frame's ID stack.
    static ImU32 ItemColor(int index) {
        ImPlotContext* ctx = ImPlot::GetCurrentContext();
        for (int n = 0; n < ctx->Plots.GetMapSize(); ++n) {
            ImPlotPlot* plot = ctx->Plots.TryGetMapData(n);
            if (!plot)
                continue;
            const ImPlotItem* item = plot->Items.GetItemByIndex(index);
            if (item && item->ID != 0)
                return item->Color;
        }
        return 0;
    }

    std::unique_ptr<TimeSeriesChart> chart_;
};
} // namespace

TEST_F(SeriesStyleTest, StyledIsOffByDefault) {
    EXPECT_FALSE(TimeSeriesDef{}.styled);
}

TEST_F(SeriesStyleTest, Styled_IsDrawnInTheStoredColor) {
    const ImU32 orange = IM_COL32(239, 110, 20, 255);
    const ImU32 faded = IM_COL32(239, 110, 20, 110);
    AddLine("A", orange, true);
    AddLine("B", faded, true);
    Frame();
    Frame();
    EXPECT_EQ(ItemColor(0), orange);
    EXPECT_EQ(ItemColor(1), faded); // alpha included
    // Styled lines added and removed around others keep their colour: it is theirs,
    // not a slot in a cycle.
    AddLine("C", IM_COL32(16, 185, 129, 255), true);
    Frame();
    Frame();
    EXPECT_EQ(ItemColor(0), orange);
    EXPECT_EQ(ItemColor(1), faded);
    EXPECT_EQ(ItemColor(2), IM_COL32(16, 185, 129, 255));
}

TEST_F(SeriesStyleTest, Unstyled_KeepsTheAutomaticColor) {
    const ImU32 orange = IM_COL32(239, 110, 20, 255);
    AddLine("A", orange, false); // the stored colour is not drawn…
    AddLine("B", orange, false);
    Frame();
    Frame();
    const ImU32 a = ItemColor(0), b = ItemColor(1);
    EXPECT_NE(a, 0u);
    EXPECT_NE(b, 0u);
    EXPECT_NE(a, b); // …several lines still tell apart on their own
}

TEST_F(SeriesStyleTest, ReadoutSwatch_MatchesTheDrawnLine) {
    const ImU32 orange = IM_COL32(239, 110, 20, 255);
    AddLine("A", orange, false); // auto-coloured: the swatch must not show the stored one
    AddLine("B", orange, true);
    Frame();
    Frame();
    const auto rows = chart_->GetLatestValues();
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].color, ItemColor(0));
    EXPECT_NE(rows[0].color, 0u);
    EXPECT_EQ(rows[1].color, ItemColor(1));
    EXPECT_EQ(rows[1].color, orange);
}

TEST(TimeSeriesChartTest, LatestPoint_PicksLargestX_NotBack) {
    // AppendPoint/UpsertPoint callers may feed timestamps out of order: "latest" is the
    // largest X, wherever it sits in the container.
    std::deque<std::pair<double, float>> pts = {
        {5.0, 50.0f}, {1.0, 10.0f}, {9.0, 90.0f}, {7.0, 70.0f}};
    double x = 0.0;
    float v = 0.0f;
    ASSERT_TRUE(TimeSeriesChart::LatestPoint(pts, x, v));
    EXPECT_DOUBLE_EQ(x, 9.0);
    EXPECT_FLOAT_EQ(v, 90.0f);
}

TEST(TimeSeriesChartTest, LatestPoint_EmptySeries_IsNoValue) {
    std::deque<std::pair<double, float>> pts;
    double x = 0.0;
    float v = 0.0f;
    EXPECT_FALSE(TimeSeriesChart::LatestPoint(pts, x, v));
}

// ── Auto-scroll: the latest point pinned at 4/5 of the axis (headless frames) ──────
// A trader switches it on to watch the right-hand end of the curves without the window
// wandering: the newest point sits at `ratio` of the width (0.8) and the window slides as
// data arrives. Gestures are injected through ImPlot::SetNextAxesLimits — the same knob
// ImPlot's wheel-zoom and drag-pan turn internally. A session axis [0, 14400] stands in
// for the trading day (09:30–15:00, lunch collapsed).

namespace {

class AutoScrollFrameTest : public ::testing::Test {
protected:
    void SetUp() override {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImPlot::CreateContext();
        ImGui::GetIO().DisplaySize = ImVec2(800, 600);
        ImGui::GetIO().Fonts->Build();
        chart_ = std::make_unique<TimeSeriesChart>("autoscroll");
        chart_->SetXAxisRange(0.0, 14400.0);
        TimeSeriesDef defA; // labelled: two series must not share one ImPlot item
        defA.label = "A";
        a_ = chart_->AddSeries(defA); // replaced by each test through SetLine()
    }
    void TearDown() override {
        chart_.reset();
        ImPlot::DestroyContext();
        ImGui::DestroyContext();
    }

    // Series "A": points from 1000 up to `xMax` every 100 (y = x).
    void SetLine(double xMax, int id = -1) {
        std::vector<double> xs, ys;
        for (double x = 1000.0; x <= xMax; x += 100.0) {
            xs.push_back(x);
            ys.push_back(x);
        }
        chart_->SetSeriesData(id < 0 ? a_ : id, xs, ys);
    }

    // Render one frame; `xLo/xHi` (both non-null) inject the X range for this frame —
    // the equivalent of the user zooming/panning between frames.
    void Frame(const double* xLo = nullptr, const double* xHi = nullptr) {
        if (xLo && xHi)
            ImPlot::SetNextAxesLimits(*xLo, *xHi, 0.0, 1.0, ImGuiCond_Always);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(800, 600));
        ImGui::Begin("host");
        chart_->Render();
        ImGui::End();
        ImGui::Render();
    }

    std::pair<double, double> SeenX() const { return chart_->GetXAxisRange(); }

    // ── Real input path ────────────────────────────────────────────────────────
    // The injected-range Frame(&lo, &hi) above models what ImPlot does to the axis range
    // after a gesture — but only a real wheel/drag proves ImPlot accepts the gesture at
    // all: an axis whose limits were set with ImPlotCond_Always is input-locked in ImPlot
    // and silently ignores both. These drive ImGui's IO queue like a user would.

    // Centre of the plot area (valid after at least one frame).
    ImVec2 PlotCenter() const {
        ImPlotPlot* plot = ImPlot::GetCurrentContext()->Plots.TryGetMapData(0);
        return ImVec2((plot->PlotRect.Min.x + plot->PlotRect.Max.x) * 0.5f,
                      (plot->PlotRect.Min.y + plot->PlotRect.Max.y) * 0.5f);
    }
    static double Width(const std::pair<double, double>& w) { return w.second - w.first; }
    // Where `x` sits across the window, 0..1.
    static double Pos(const std::pair<double, double>& w, double x) { return (x - w.first) / Width(w); }
    void Hover(ImVec2 p) {
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        Frame();
    }
    void Wheel(float dy) {
        ImGui::GetIO().AddMouseWheelEvent(0.0f, dy);
        Frame();
    }
    // Press at screen x `fromX` (plot row), move to `toX`, release — both inside the display.
    void Drag(float fromX, float toX) {
        ImGuiIO& io = ImGui::GetIO();
        const float y = PlotCenter().y;
        io.AddMousePosEvent(fromX, y);
        Frame();
        io.AddMouseButtonEvent(0, true);
        Frame();
        io.AddMousePosEvent(toX, y);
        Frame();
        Frame();
        io.AddMouseButtonEvent(0, false);
        Frame();
    }
    // Following on a 2000-wide window over series "A" ending at 6000.
    void FollowAt6000() {
        SetLine(6000.0);
        chart_->SetAutoScrollSpan(2000.0);
        chart_->SetAutoScrollEnabled(true);
        Frame();
        Frame();
        // 6000 − 0.9·2000 = 4200, with 200 of look-ahead room on the right.
        EXPECT_NEAR(SeenX().first, 4200.0, 1e-6);
        EXPECT_NEAR(SeenX().second, 6200.0, 1e-6);
    }

    std::unique_ptr<TimeSeriesChart> chart_;
    int a_ = -1;
};

void ExpectWindow(const std::pair<double, double>& seen, double lo, double hi) {
    EXPECT_NEAR(seen.first, lo, 1e-6);
    EXPECT_NEAR(seen.second, hi, 1e-6);
}
} // namespace

TEST(TimeSeriesChartTest, AutoScrollWindow_PutsLatestAtTheRatio) {
    // No domain: [400 − ratio·200, 400 + (1 − ratio)·200]
    ExpectWindow(TimeSeriesChart::AutoScrollWindow(400.0, 200.0, 0.9, false, 0, 0), 220.0, 420.0);
    ExpectWindow(TimeSeriesChart::AutoScrollWindow(400.0, 200.0, 0.8, false, 0, 0), 240.0, 440.0);
    ExpectWindow(TimeSeriesChart::AutoScrollWindow(400.0, 200.0, 0.5, false, 0, 0), 300.0, 500.0);
}

TEST(TimeSeriesChartTest, AutoScrollWindow_EarlyInSession_HeldAtTheDomainStart) {
    // Raw window [-60, 140] would show before the open: shifted right to start at 0.
    ExpectWindow(TimeSeriesChart::AutoScrollWindow(100.0, 200.0, 0.8, true, 0.0, 1000.0), 0.0, 200.0);
}

TEST(TimeSeriesChartTest, AutoScrollWindow_LateInSession_HeldAtTheDomainEnd) {
    // Raw [8230, 8430] would run past the close: shifted left to end at 8400.
    ExpectWindow(TimeSeriesChart::AutoScrollWindow(8390.0, 200.0, 0.8, true, 0.0, 8400.0), 8200.0,
                 8400.0);
}

TEST(TimeSeriesChartTest, AutoScrollWindow_WiderThanDomain_PinnedToItsStart) {
    ExpectWindow(TimeSeriesChart::AutoScrollWindow(500.0, 2000.0, 0.8, true, 0.0, 1000.0), 0.0,
                 2000.0);
}

TEST(TimeSeriesChartTest, AutoScrollWindow_InvalidInputs_ReturnsZero) {
    ExpectWindow(TimeSeriesChart::AutoScrollWindow(400.0, 0.0, 0.8, false, 0, 0), 0.0, 0.0);
    ExpectWindow(TimeSeriesChart::AutoScrollWindow(400.0, -5.0, 0.8, false, 0, 0), 0.0, 0.0);
    ExpectWindow(TimeSeriesChart::AutoScrollWindow(400.0, 200.0, 1.0, false, 0, 0), 0.0, 0.0);
    ExpectWindow(TimeSeriesChart::AutoScrollWindow(400.0, 200.0, 0.0, false, 0, 0), 0.0, 0.0);
}

TEST_F(AutoScrollFrameTest, OffByDefault_TheConfiguredRangeStays) {
    SetLine(4000.0);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 0.0, 14400.0);
    EXPECT_FALSE(chart_->AutoScrollEnabled());
    EXPECT_FALSE(chart_->AutoScrollPaused());
}

TEST_F(AutoScrollFrameTest, Enabled_LatestPointSitsAtNineTenths) {
    SetLine(4000.0);
    chart_->SetAutoScrollSpan(2000.0);
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    // 4000 − 0.9·2000 = 2200; the last tenth (4200 − 4000) stays empty.
    ExpectWindow(SeenX(), 2200.0, 4200.0);
    EXPECT_FALSE(chart_->AutoScrollPaused());
}

TEST_F(AutoScrollFrameTest, Enabled_EarlySession_WindowHeldAtTheOpen) {
    SetLine(1000.0);
    chart_->SetAutoScrollSpan(2000.0);
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    // Nothing exists before 09:30: the window starts there and the latest point (1000)
    // travels right until it reaches the anchor.
    ExpectWindow(SeenX(), 0.0, 2000.0);
}

TEST_F(AutoScrollFrameTest, NewData_SlidesTheWindow) {
    SetLine(4000.0);
    chart_->SetAutoScrollSpan(2000.0);
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 2200.0, 4200.0);
    SetLine(6000.0);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 4200.0, 6200.0);
    SetLine(7000.0);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 5200.0, 7200.0);
}

TEST_F(AutoScrollFrameTest, EndOfSession_WindowHeldAtTheClose) {
    SetLine(14390.0);
    chart_->SetAutoScrollSpan(2000.0);
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 12400.0, 14400.0);
}

TEST_F(AutoScrollFrameTest, WheelZoom_KeepsTheNewWidthAndStaysAnchored) {
    SetLine(6000.0);
    chart_->SetAutoScrollSpan(2000.0);
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 4200.0, 6200.0);
    // The user zooms in to a width of 1000 around where the mouse happens to be
    // ([5000, 6000]): the width is adopted, the latest point re-pinned at 9/10.
    const double zLo = 5000.0, zHi = 6000.0;
    Frame(&zLo, &zHi);
    ExpectWindow(SeenX(), 5100.0, 6100.0);
    EXPECT_FALSE(chart_->AutoScrollPaused());
    // …and later data still slides the narrower window.
    SetLine(7000.0);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 6100.0, 7100.0);
}

// Real wheel events while following. The window is written into the axis directly for
// exactly this reason: with ImPlot::SetupAxisLimits(…, ImPlotCond_Always) the X axis is
// input-locked in ImPlot and the wheel did nothing at all (caught only by this test —
// the injected-range tests above cannot see an input lock).
TEST_F(AutoScrollFrameTest, RealWheel_WhileFollowing_ZoomsAndKeepsFollowing) {
    FollowAt6000();
    Hover(PlotCenter());
    const double w0 = Width(SeenX());
    Wheel(1.0f); // zoom in
    Frame();
    const std::pair<double, double> in = SeenX();
    EXPECT_LT(Width(in), w0 * 0.95) << "wheel-in must narrow the window, got " << in.first << ".."
                                    << in.second;
    EXPECT_NEAR(Pos(in, 6000.0), 0.9, 1e-3); // still pinned at the anchor
    EXPECT_FALSE(chart_->AutoScrollPaused());
    Wheel(-1.0f); // zoom out
    Frame();
    const std::pair<double, double> out = SeenX();
    EXPECT_GT(Width(out), Width(in) * 1.05) << "wheel-out must widen the window, got " << out.first
                                            << ".." << out.second;
    EXPECT_NEAR(Pos(out, 6000.0), 0.9, 1e-3);
    EXPECT_FALSE(chart_->AutoScrollPaused());
    // The zoomed width is the working width: new data slides a window that size.
    const double wZoomed = Width(out);
    SetLine(7000.0);
    Frame();
    Frame();
    EXPECT_NEAR(Width(SeenX()), wZoomed, 1e-6);
    EXPECT_NEAR(Pos(SeenX(), 7000.0), 0.9, 1e-3);
}

// Real drag while following: the view moves with the mouse (the X axis is not pan-locked),
// the follow pauses, and dragging back to the follow position resumes.
TEST_F(AutoScrollFrameTest, RealDrag_WhileFollowing_PausesThenResumesWhenDraggedBack) {
    FollowAt6000();
    const ImRect rect = ImPlot::GetCurrentContext()->Plots.TryGetMapData(0)->PlotRect;
    // Dragging the plot to the right pulls earlier data into view (the window moves left).
    Drag(PlotCenter().x, PlotCenter().x + 40.0f);
    Frame();
    const std::pair<double, double> dragged = SeenX();
    EXPECT_NEAR(Width(dragged), 2000.0, 1.0) << "a drag keeps the width, got " << dragged.first
                                             << ".." << dragged.second;
    EXPECT_LT(dragged.first, 4100.0) << "dragging right must move the window to earlier data, got "
                                     << dragged.first;
    EXPECT_TRUE(chart_->AutoScrollPaused());
    // New data must not yank the view back while paused.
    SetLine(7000.0);
    Frame();
    Frame();
    ExpectWindow(SeenX(), dragged.first, dragged.second);
    EXPECT_TRUE(chart_->AutoScrollPaused());
    // Dragging left again (pressed near the right edge so the gesture stays on screen): once
    // the right edge is back at the follow position (7000 + 0.1·2000 = 7200) the follow
    // resumes and re-anchors.
    const double pxToX = 2000.0 / rect.GetWidth();
    const double needX = 7200.0 - dragged.second + 20.0 * pxToX; // 20 px past the threshold
    const float fromX = rect.Max.x - 20.0f;
    Drag(fromX, fromX - static_cast<float>(needX / pxToX));
    Frame();
    ASSERT_FALSE(chart_->AutoScrollPaused());
    ExpectWindow(SeenX(), 5200.0, 7200.0);
}

TEST_F(AutoScrollFrameTest, ZoomOut_IsCappedAtTheConfiguredRange) {
    SetLine(6000.0);
    chart_->SetAutoScrollSpan(2000.0);
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    // Zooming out past the whole day shows exactly the whole day.
    const double zLo = 0.0, zHi = 30000.0;
    Frame(&zLo, &zHi);
    ExpectWindow(SeenX(), 0.0, 14400.0);
}

TEST_F(AutoScrollFrameTest, Drag_PausesUntilDraggedBackToTheFollowPosition) {
    SetLine(6000.0);
    chart_->SetAutoScrollSpan(2000.0);
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 4200.0, 6200.0);
    // Drag left to look at the morning: the view stays where the user put it.
    const double pLo = 3000.0, pHi = 5000.0;
    Frame(&pLo, &pHi);
    Frame();
    ExpectWindow(SeenX(), 3000.0, 5000.0);
    EXPECT_TRUE(chart_->AutoScrollPaused());
    // New data must not yank the view back while paused.
    SetLine(7000.0);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 3000.0, 5000.0);
    EXPECT_TRUE(chart_->AutoScrollPaused());
    // Right edge 100 s short of the follow position (7000 + 0.1·2000 = 7200) is not enough.
    const double rLo = 5100.0, rHi = 7100.0;
    Frame(&rLo, &rHi);
    EXPECT_TRUE(chart_->AutoScrollPaused());
    // Right edge reaching the follow position resumes: re-anchored on the latest (7000).
    const double bLo = 5200.0, bHi = 7200.0;
    Frame(&bLo, &bHi);
    EXPECT_FALSE(chart_->AutoScrollPaused());
    ExpectWindow(SeenX(), 5200.0, 7200.0);
}

TEST_F(AutoScrollFrameTest, ResumeAutoScroll_ReanchorsImmediately) {
    SetLine(6000.0);
    chart_->SetAutoScrollSpan(2000.0);
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    const double pLo = 3000.0, pHi = 5000.0;
    Frame(&pLo, &pHi);
    Frame();
    EXPECT_TRUE(chart_->AutoScrollPaused());
    chart_->ResumeAutoScroll();
    Frame();
    EXPECT_FALSE(chart_->AutoScrollPaused());
    ExpectWindow(SeenX(), 4200.0, 6200.0);
}

TEST_F(AutoScrollFrameTest, HiddenSeries_DoesNotDriveTheAnchor) {
    SetLine(4000.0);
    TimeSeriesDef defB;
    defB.label = "B";
    const int b = chart_->AddSeries(defB);
    SetLine(9000.0, b);
    chart_->SetAutoScrollSpan(2000.0);
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    Frame();
    ExpectWindow(SeenX(), 7200.0, 9200.0); // B's end drives the anchor while shown
    ImPlotContext* ctx = ImPlot::GetCurrentContext();
    ImPlotPlot* plot = ctx->Plots.TryGetMapData(0);
    ASSERT_NE(plot, nullptr);
    ImPlotItem* itemB = plot->Items.GetItemByIndex(1);
    ASSERT_NE(itemB, nullptr);
    itemB->Show = false; // the legend click
    Frame();
    Frame();
    ExpectWindow(SeenX(), 2200.0, 4200.0); // now A's end does
}

TEST_F(AutoScrollFrameTest, ToggledOff_LeavesTheViewWhereItIs) {
    SetLine(6000.0);
    chart_->SetAutoScrollSpan(2000.0);
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 4200.0, 6200.0);
    chart_->SetAutoScrollEnabled(false);
    SetLine(7000.0);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 4200.0, 6200.0); // no longer following
    // Re-enabled: the explicit span is re-applied on the current latest point.
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 5200.0, 7200.0);
}

TEST_F(AutoScrollFrameTest, NoSpanGiven_StartsFromTheZoomInView) {
    SetLine(6000.0);
    Frame();
    Frame();
    const double zLo = 2000.0, zHi = 8000.0; // the user's own zoom, width 6000
    Frame(&zLo, &zHi);
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 600.0, 6600.0); // 6000 − 0.9·6000
}

TEST_F(AutoScrollFrameTest, Anchor_IsConfigurable) {
    SetLine(6000.0);
    chart_->SetAutoScrollSpan(2000.0);
    chart_->SetAutoScrollAnchor(0.5);
    chart_->SetAutoScrollEnabled(true);
    Frame();
    Frame();
    ExpectWindow(SeenX(), 5000.0, 7000.0);
}

// A keyboard pan applies through ImPlotCond_Always for one frame; the widget's own Once seed
// clears that state next frame, so the mouse must still be able to zoom afterwards — real
// keys, then a real wheel (guards the input-lock regression the wheel test above caught).
TEST_F(AutoScrollFrameTest, KeyboardPan_DoesNotLockMouseInput) {
    SetLine(6000.0);
    Frame();
    Frame();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    // A click gives the plot keyboard focus, as it would for a user.
    const ImVec2 c = PlotCenter();
    io.AddMousePosEvent(c.x, c.y);
    Frame();
    io.AddMouseButtonEvent(0, true);
    Frame();
    io.AddMouseButtonEvent(0, false);
    Frame();
    Frame();
    const double w0 = Width(SeenX());
    io.AddKeyEvent(ImGuiKey_LeftArrow, true);
    Frame();
    io.AddKeyEvent(ImGuiKey_LeftArrow, false);
    Frame();
    Frame();
    // Left = pan 10% of the visible span towards earlier data; width unchanged.
    EXPECT_NEAR(SeenX().first, -0.1 * w0, 1.0);
    EXPECT_NEAR(Width(SeenX()), w0, 1.0);
    // …and the mouse still zooms afterwards.
    Wheel(1.0f);
    Frame();
    EXPECT_LT(Width(SeenX()), w0 * 0.95);
}

// ── Session-aligned X ticks (pure MakeSessionTicks math) ──────────────────────
// 日内轴:开收盘边界必须落在刻度上,即使步长不能整除时段;午休折叠处(11:30 与
// 13:00 同轴位)只出一个刻度。纯函数,无需 ImPlot 帧。

TEST(TimeSeriesChartTest, MakeSessionTicks_BoundaryAnchorsIncluded) {
    // A-share sessions: 09:30–11:30 (axis 0–7200) and 13:00–15:00 (axis 7200–14400).
    // A step of 8000 never lands on the 13:00 boundary (axis 7200) — the session
    // variant must still tick it.
    const SessionAxis axis = SessionAxis::AShareFutures();
    auto t = TimeSeriesChart::MakeSessionTicks(axis, 0.0, 14400.0, 8000.0, 200);
    // grid {0, 8000} ∪ anchors {0, 7200, 14400} → sorted {0, 7200, 8000, 14400}
    ASSERT_EQ(t.size(), 4u);
    EXPECT_DOUBLE_EQ(t[0], 0.0);
    EXPECT_DOUBLE_EQ(t[1], 7200.0);   // the 13:00 session open
    EXPECT_DOUBLE_EQ(t[2], 8000.0);
    EXPECT_DOUBLE_EQ(t[3], 14400.0);  // the 15:00 close
}

TEST(TimeSeriesChartTest, MakeSessionTicks_AlignedStep_DedupsSharedBoundary) {
    const SessionAxis axis = SessionAxis::AShareFutures();
    auto t = TimeSeriesChart::MakeSessionTicks(axis, 0.0, 14400.0, 3600.0, 200);
    // grid {0,3600,…,14400} ∪ anchors {0,7200,14400} — the lunch boundary (11:30/13:00)
    // shares axis coordinate 7200 and must produce exactly one tick.
    ASSERT_EQ(t.size(), 5u);
    EXPECT_DOUBLE_EQ(t[2], 7200.0);
    EXPECT_DOUBLE_EQ(t[4], 14400.0);
}

TEST(TimeSeriesChartTest, MakeSessionTicks_WindowClipsBoundaries) {
    const SessionAxis axis = SessionAxis::AShareFutures();
    auto t = TimeSeriesChart::MakeSessionTicks(axis, 1000.0, 5000.0, 2000.0, 200);
    // Visible window [1000,5000]: grid {2000,4000}; both anchors (0, 7200) are outside.
    ASSERT_EQ(t.size(), 2u);
    EXPECT_DOUBLE_EQ(t[0], 2000.0);
    EXPECT_DOUBLE_EQ(t[1], 4000.0);
}

TEST(TimeSeriesChartTest, MakeSessionTicks_OverBudget_Empty) {
    const SessionAxis axis = SessionAxis::AShareFutures();
    auto t = TimeSeriesChart::MakeSessionTicks(axis, 0.0, 14400.0, 1.0, 200);
    EXPECT_TRUE(t.empty());
}

// ── X-axis tick spacing (pure MakeTicks math) ───────────────────────────────────
// 与 Y 轴同构:乘加(不累加)防漂移、预算守卫防标签洪水。纯函数,无需 ImPlot 帧。

TEST(TimeSeriesChartTest, MakeTicks_AlignsFirstTickUpToStep) {
    auto t = TimeSeriesChart::MakeTicks(0.5, 5.5, 1.0, TimeSeriesChart::kMaxXTicks);
    ASSERT_EQ(t.size(), 5u);
    EXPECT_DOUBLE_EQ(t.front(), 1.0);
    EXPECT_DOUBLE_EQ(t.back(), 5.0);
}

TEST(TimeSeriesChartTest, MakeTicks_EvenStep_LandsOnRoundNumbers) {
    auto t = TimeSeriesChart::MakeTicks(0.0, 10.0, 2.0, TimeSeriesChart::kMaxXTicks);
    ASSERT_EQ(t.size(), 6u);
    for (int i = 0; i < 6; ++i)
        EXPECT_DOUBLE_EQ(t[(size_t) i], 2.0 * i);
}

TEST(TimeSeriesChartTest, MakeTicks_OverBudget_ReturnsEmpty) {
    // step 1 over [0,100000] would push 100k labels — the budget guard must refuse.
    auto t = TimeSeriesChart::MakeTicks(0.0, 100000.0, 1.0, TimeSeriesChart::kMaxXTicks);
    EXPECT_TRUE(t.empty());
}

TEST(TimeSeriesChartTest, MakeTicks_MultiplicationDoesNotDrift) {
    // 0.1 × 3000 ticks: accumulation would visibly drift off 300.0; multiplication must
    // not, and the sequence must stay strictly increasing.
    auto t = TimeSeriesChart::MakeTicks(0.0, 300.0, 0.1, 4000);
    ASSERT_EQ(t.size(), 3001u);
    EXPECT_NEAR(t.back(), 300.0, 1e-9);
    for (size_t i = 1; i < t.size(); ++i)
        EXPECT_GT(t[i], t[i - 1]);
}

TEST(TimeSeriesChartTest, MakeTicks_InvalidInputs_ReturnEmpty) {
    EXPECT_TRUE(TimeSeriesChart::MakeTicks(0.0, 10.0, 0.0, 200).empty());   // step <= 0
    EXPECT_TRUE(TimeSeriesChart::MakeTicks(10.0, 10.0, 1.0, 200).empty());  // hi <= lo
    EXPECT_TRUE(TimeSeriesChart::MakeTicks(0.0, 10.0, 1.0, 0).empty());     // maxTicks <= 0
}
