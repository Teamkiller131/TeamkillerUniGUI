#include <unigui/core/decimate.h>
#include <unigui/fx/effect_scope.h>
#include <unigui/widgets/timeseries_chart.h>

#include <imgui_internal.h> // SetKeyOwner (key ownership while nav-focused)
#include <implot_internal.h> // ImPlotItem::Show — legend-toggled (hidden) items drive no Y fit

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace unigui {

TimeSeriesChart::TimeSeriesChart(std::string name)
        : FluentWidget<TimeSeriesChart>(std::move(name)) {}

int TimeSeriesChart::AddSeries(TimeSeriesDef def) {
    int id = nextId_++;
    series_.push_back({id, std::move(def), {}});
    return id;
}

void TimeSeriesChart::RemoveSeries(int id) {
    series_.erase(
        std::remove_if(series_.begin(), series_.end(), [id](auto& s) { return s.id == id; }),
        series_.end());
}

void TimeSeriesChart::ClearAll() {
    series_.clear();
}

void TimeSeriesChart::SetSlidingWindow(int maxPoints) {
    slidingWindow_ = maxPoints;
}
void TimeSeriesChart::SetYAxisAutoFit(bool on) {
    yAutoFit_ = on;
}
void TimeSeriesChart::SetYRangeFit(bool on) {
    yRangeFit_ = on;
}
void TimeSeriesChart::SetYAxisRange(double min, double max) {
    yAutoFit_ = false;
    // Only a CHANGED range asks to be applied. Callers legitimately re-assert the same
    // range every frame from inside a render loop; treating that as "apply again" would
    // force the axis on every frame and the user could never pan or zoom away from it.
    if (min != yMin_ || max != yMax_)
        yRangeApplyPending_ = true;
    yMin_ = min;
    yMax_ = max;
}
void TimeSeriesChart::SetAutoScrollEnabled(bool on) {
    // Apps re-assert the toggle every frame: only an actual change resets the follow.
    if (on == autoScroll_)
        return;
    autoScroll_ = on;
    autoScrollPaused_ = false;
    autoScrollArmed_ = false;
    autoSpanCur_ = 0.0; // picked afresh (explicit span, else the zoom in view) on the first anchored frame
}
void TimeSeriesChart::ResumeAutoScroll() {
    autoScrollPaused_ = false;
    autoScrollArmed_ = false;
}
void TimeSeriesChart::SetAutoScrollAnchor(double ratio) {
    autoScrollAnchor_ = (std::isfinite(ratio) && ratio > 0.0 && ratio < 1.0) ? ratio : 0.9;
}
void TimeSeriesChart::SetXAxisRange(double min, double max) {
    xRangeSet_ = true;
    xMin_ = min;
    xMax_ = max;
}

std::vector<double> TimeSeriesChart::MakeTicks(double lo, double hi, double step, int maxTicks) {
    if (!(step > 0.0) || !(hi > lo) || maxTicks <= 0)
        return {};
    // Align the first tick up to a multiple of `step`, then multiply rather than
    // accumulate: `v += step` drifts over hundreds of iterations and the labels stop
    // landing on round numbers.
    const double first = std::ceil(lo / step) * step;
    const double spanTicks = (hi - first) / step;
    // Count first, emit second: a step of 1 over a range of 100000 would otherwise push
    // 100k labels through ImPlot and hang the frame. Over budget = fall back to
    // automatic ticks; a black smear of overlapping labels would be no more useful than
    // the wrong step.
    if (spanTicks < 0.0 || spanTicks >= (double) maxTicks)
        return {};
    std::vector<double> ticks;
    ticks.reserve((size_t) spanTicks + 2);
    for (int i = 0; i <= (int) spanTicks; ++i)
        ticks.push_back(first + step * i);
    return ticks;
}

std::vector<double> TimeSeriesChart::MakeSessionTicks(const SessionAxis& axis, double lo,
                                                      double hi, double step, int maxTicks) {
    if (!(step > 0.0) || !(hi > lo) || maxTicks <= 0)
        return {};
    // Boundary anchors: the axis coordinates of every span start/end. On a collapsed
    // (gap-free) axis, span i's end and span i+1's start share one coordinate — the
    // dedup below collapses them to a single tick (formatted as the next span's open).
    std::vector<double> anchors;
    for (const auto& s : axis.Spans()) {
        anchors.push_back(axis.ToAxis(s.startSec));
        anchors.push_back(axis.ToAxis(s.endSec));
    }
    std::sort(anchors.begin(), anchors.end());
    anchors.erase(std::unique(anchors.begin(), anchors.end()), anchors.end());

    // The step grid (multiplication-based, like MakeTicks) plus the boundary anchors;
    // sort + dedup so anchors interleave correctly into the grid.
    std::vector<double> ticks;
    const double first = std::ceil(lo / step) * step;
    const double spanTicks = (hi - first) / step;
    // Count first, emit second — same budget guard as MakeTicks (a step of 1 over a
    // range of 100000 would otherwise push 100k labels through ImPlot and hang the
    // frame; and the first frame's ±1e300 placeholder window must bail before any
    // allocation).
    if (spanTicks < 0.0 || spanTicks >= (double) maxTicks)
        return {};
    ticks.reserve((size_t) spanTicks + anchors.size() + 2);
    for (int i = 0; i <= (int) spanTicks; ++i)
        ticks.push_back(first + step * i);
    for (double a : anchors)
        if (a >= lo && a <= hi)
            ticks.push_back(a);
    std::sort(ticks.begin(), ticks.end());
    ticks.erase(std::unique(ticks.begin(), ticks.end()), ticks.end());
    if (ticks.size() >= (size_t) maxTicks)
        return {}; // budget guard: fall back to automatic ticks
    return ticks;
}
void TimeSeriesChart::SetXAxisLabel(const std::string& l) {
    xLabel_ = l;
}
void TimeSeriesChart::SetYAxisLabel(const std::string& l) {
    yLabel_ = l;
}
int TimeSeriesChart::AddRefLine(std::string label, double value, ImU32 color) {
    int id = nextRefId_++;
    refLines_.push_back({id, std::move(label), value, color});
    return id;
}

void TimeSeriesChart::RemoveRefLine(int id) {
    refLines_.erase(std::remove_if(refLines_.begin(), refLines_.end(),
                                   [id](const auto& line) { return line.id == id; }),
                    refLines_.end());
}
void TimeSeriesChart::AppendPoint(int seriesId, float value, double timestamp) {
    for (auto& s : series_) {
        if (s.id != seriesId)
            continue;
        double ts = (timestamp < 0) ? frameCounter_ : timestamp;
        s.points.push_back({ts, value});
        // Trim sliding window
        while ((int) s.points.size() > slidingWindow_)
            s.points.pop_front();
        return;
    }
}

void TimeSeriesChart::UpsertPoint(int seriesId, float value, double timestamp) {
    for (auto& s : series_) {
        if (s.id != seriesId)
            continue;
        const double ts = (timestamp < 0) ? frameCounter_ : timestamp;
        // Update in place if a point with this exact timestamp key exists.
        for (auto& p : s.points) {
            if (p.first == ts) {
                p.second = value;
                return;
            }
        }
        // Otherwise behave like AppendPoint (append + sliding-window trim).
        s.points.push_back({ts, value});
        while ((int) s.points.size() > slidingWindow_)
            s.points.pop_front();
        return;
    }
}

void TimeSeriesChart::SetSessionAxis(SessionAxis axis) {
    sessionAxis_ = axis;
    xAxisFmt_ = [axis = std::move(axis)](double value, char* buf, int size, void*) -> int {
        const std::string label = axis.FormatAxis(value);
        return std::snprintf(buf, static_cast<size_t>(size), "%s", label.c_str());
    };
}

void TimeSeriesChart::SetSeriesData(int seriesId, const std::vector<double>& xs,
                                    const std::vector<double>& ys) {
    const size_t n = std::min(xs.size(), ys.size());
    for (auto& s : series_) {
        if (s.id != seriesId)
            continue;
        std::vector<std::pair<double, double>> pts;
        pts.reserve(n);
        for (size_t i = 0; i < n; ++i)
            pts.push_back({xs[i], ys[i]});
        // Time-order, then keep only the most recent sliding-window points.
        std::sort(pts.begin(), pts.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        size_t start = 0;
        if (slidingWindow_ > 0 && pts.size() > (size_t) slidingWindow_)
            start = pts.size() - (size_t) slidingWindow_;
        s.points.clear();
        for (size_t i = start; i < pts.size(); ++i)
            s.points.push_back({pts[i].first, (float) pts[i].second});

        // Decimate for rendering when a cap is set and exceeded (shape-preserving
        // LTTB) — a huge tick/spread series plots fast without visual loss.
        if (maxRenderPoints_ > 0 && (int) s.points.size() > maxRenderPoints_) {
            std::vector<double> dx(s.points.size()), dy(s.points.size());
            for (size_t i = 0; i < s.points.size(); ++i) {
                dx[i] = s.points[i].first;
                dy[i] = (double) s.points[i].second;
            }
            const auto idx =
                LttbIndices(dx.data(), dy.data(), dx.size(), (size_t) maxRenderPoints_);
            auto kept = s.points;
            kept.clear();
            for (size_t i : idx)
                kept.push_back(s.points[i]);
            s.points.swap(kept);
        }
        return;
    }
}

void TimeSeriesChart::SetMaxRenderPoints(int n) {
    maxRenderPoints_ = n < 0 ? 0 : n;
}

int TimeSeriesChart::GetSeriesPointCount(int seriesId) const {
    for (const auto& s : series_)
        if (s.id == seriesId)
            return (int) s.points.size();
    return -1;
}

bool TimeSeriesChart::LatestPoint(const std::deque<std::pair<double, float>>& pts, double& x,
                                  float& value) {
    if (pts.empty())
        return false;
    size_t best = 0;
    for (size_t i = 1; i < pts.size(); ++i)
        if (pts[i].first > pts[best].first)
            best = i;
    x = pts[best].first;
    value = pts[best].second;
    return true;
}

void TimeSeriesChart::DrawLatestValues() {
    if (latestRows_.empty())
        return;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // Plotting area in pixels = the two corners of the (X1, Y1) limits. Axes are passed
    // explicitly: a Y3 series leaves Y3 as ImPlot's current axis after its PlotLine.
    const ImPlotRect lim = ImPlot::GetPlotLimits(ImAxis_X1, ImAxis_Y1);
    const ImVec2 tl = ImPlot::PlotToPixels(lim.X.Min, lim.Y.Max, ImAxis_X1, ImAxis_Y1);
    const ImVec2 br = ImPlot::PlotToPixels(lim.X.Max, lim.Y.Min, ImAxis_X1, ImAxis_Y1);
    const ImRect plot(ImVec2(std::min(tl.x, br.x), std::min(tl.y, br.y)),
                      ImVec2(std::max(tl.x, br.x), std::max(tl.y, br.y)));
    const float textH = ImGui::GetTextLineHeight();
    const float rowH = textH * 1.3f;
    const float pad = std::max(4.0f, textH * 0.3f);
    const float swatch = std::max(4.0f, textH * 0.42f);
    const float gap = std::max(3.0f, textH * 0.2f);

    // Value column: format once, measure the widest so the numbers line up right-aligned.
    std::vector<std::string> texts;
    texts.reserve(latestRows_.size());
    float labelW = 0.0f, valueW = 0.0f;
    for (const auto& row : latestRows_) {
        if (!row.hasValue) {
            texts.emplace_back("--");
        } else if (latestFmt_) {
            texts.push_back(latestFmt_(row.value));
        } else {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.2f", row.value);
            texts.emplace_back(buf);
        }
        valueW = std::max(valueW, ImGui::CalcTextSize(texts.back().c_str()).x);
        if (!row.label.empty())
            labelW = std::max(labelW, ImGui::CalcTextSize(row.label.c_str()).x);
    }
    const bool hasLabel = labelW > 0.0f;

    // Plot area collapsed to nothing (window minimized / panel dragged shut): nothing to draw on.
    if (plot.Max.x - plot.Min.x < 1.0f || plot.Max.y - plot.Min.y < 1.0f)
        return;
    const ImVec2 origin(plot.Min.x + gap, plot.Min.y + pad * 0.5f);
    const float width = pad * 2 + swatch + gap + (hasLabel ? labelW + gap * 2 : 0) + valueW;
    const ImVec2 blockMax(origin.x + width, origin.y + pad + rowH * (float) latestRows_.size());

    dl->PushClipRect(plot.Min, plot.Max, true);
    // Same tint as the legend panel, but denser: the block sits over the left end of the
    // curves (intraday charts start at the left edge) and the numbers must stay legible
    // when lines pass behind it — yet a spike hiding under it should still show through
    // faintly, so the reader knows it is there. (The legend is more translucent because
    // it only names the lines.) Drawn before EndPlot, so the legend/annotations ImPlot
    // appends there stay on top of it.
    ImVec4 panelBg = ImPlot::GetStyleColorVec4(ImPlotCol_LegendBg);
    panelBg.w = 0.8f;
    dl->AddRectFilled(origin, blockMax, ImGui::GetColorU32(panelBg), 3.0f);
    const ImU32 textCol = ImGui::GetColorU32(ImGuiCol_Text);
    const ImU32 noDataCol = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    float y = origin.y + pad;
    for (size_t i = 0; i < latestRows_.size(); ++i, y += rowH) {
        const LatestValue& row = latestRows_[i];
        const float swY = y + (textH - swatch) * 0.5f;
        dl->AddRectFilled(ImVec2(origin.x + pad, swY),
                          ImVec2(origin.x + pad + swatch, swY + swatch), row.color);
        float x = origin.x + pad + swatch + gap;
        if (hasLabel) {
            if (!row.label.empty())
                dl->AddText(ImVec2(x, y), row.color, row.label.c_str());
            x += labelW + gap * 2;
        }
        dl->AddText(ImVec2(x + valueW - ImGui::CalcTextSize(texts[i].c_str()).x, y),
                    row.hasValue ? textCol : noDataCol, texts[i].c_str());
    }
    dl->PopClipRect();
}

std::pair<double, double> TimeSeriesChart::AutoScrollWindow(double xLatest, double span,
                                                            double ratio, bool hasDomain,
                                                            double domainMin, double domainMax) {
    if (!(span > 0.0) || !(ratio > 0.0 && ratio < 1.0))
        return {0.0, 0.0};
    double lo = xLatest - ratio * span;
    double hi = lo + span;
    if (hasDomain && domainMax > domainMin) {
        if (span >= domainMax - domainMin)
            return {domainMin, domainMin + span}; // wider than the domain: pin to its start
        if (lo < domainMin) {
            hi += domainMin - lo;
            lo = domainMin;
        }
        if (hi > domainMax) {
            lo -= hi - domainMax;
            hi = domainMax;
        }
    }
    return {lo, hi};
}

namespace {

// Writes the X window straight into the axis. Deliberately NOT
// ImPlot::SetupAxisLimits(…, ImPlotCond_Always): ImPlot treats an Always range as locked
// for input (ImPlotAxis::IsRangeLocked → IsInputLocked), so a window driven that way can
// never be wheel-zoomed or dragged — while following, the wheel did nothing at all until
// this went in directly, and only a real wheel event in the tests showed it (a test that
// injects the zoomed range cannot see an input lock). RangeCond is left as Once, the state
// the widget's own seeded range leaves. Call it before the setup phase locks (SetupFinish
// refreshes the transforms); SetRange refreshes them itself, so a later call still renders
// correctly.
void SetXWindowDirect(double lo, double hi) {
    ImPlotAxis& ax = ImPlot::GetCurrentContext()->CurrentPlot->Axes[ImAxis_X1];
    ax.SetRange(lo, hi);
    ax.HasRange = true;
    ax.RangeCond = ImPlotCond_Once;
}

} // namespace

void TimeSeriesChart::ApplyAutoScroll(double inMin, double inMax, bool skipThisFrame) {
    // Latest X over the visible series (legend-hidden ones do not count, as for the fit).
    double xLatest = 0.0;
    bool hasLatest = false;
    for (size_t i = 0; i < series_.size(); ++i) {
        if (i < legendHidden_.size() && legendHidden_[i])
            continue;
        double x = 0.0;
        float v = 0.0f;
        if (LatestPoint(series_[i].points, x, v) && (!hasLatest || x > xLatest)) {
            xLatest = x;
            hasLatest = true;
        }
    }

    // What became of the window we forced last frame? ImPlot applied the user's gestures
    // to the axis range inside EndPlot, so a range other than the one we set is input:
    // a different width is a zoom (keep it), the same width moved sideways is a pan.
    const double setSpan = autoSetMax_ - autoSetMin_;
    if (autoScrollArmed_ && setSpan > 0.0 && !skipThisFrame) {
        const double inSpan = inMax - inMin;
        const double eps = 1e-6 * setSpan;
        if (inSpan > 0.0 && std::fabs(inSpan - setSpan) > eps) {
            autoSpanCur_ = inSpan;
            autoScrollArmed_ = false; // re-anchor below with the new width
        } else if (std::fabs(inMin - autoSetMin_) > eps) {
            autoScrollPaused_ = true; // the user is looking somewhere else
        }
    }
    if (autoScrollPaused_) {
        // Resumes once the view's right edge is back at (or past) the follow position.
        const double followRight = xLatest + (1.0 - autoScrollAnchor_) * autoSpanCur_;
        if (hasLatest && autoSpanCur_ > 0.0 && inMax >= followRight - 0.02 * autoSpanCur_) {
            autoScrollPaused_ = false;
            autoScrollArmed_ = false;
        } else {
            return;
        }
    }
    if (!hasLatest)
        return;
    if (!(autoSpanCur_ > 0.0))
        autoSpanCur_ = autoScrollSpan_ > 0.0 ? autoScrollSpan_ : inMax - inMin;
    if (!(autoSpanCur_ > 0.0))
        return;
    double span = autoSpanCur_;
    if (xRangeSet_ && xMax_ > xMin_)
        span = std::min(span, xMax_ - xMin_); // never wider than the configured range
    const auto [lo, hi] = AutoScrollWindow(xLatest, span, autoScrollAnchor_, xRangeSet_, xMin_, xMax_);
    if (!(hi > lo))
        return;
    SetXWindowDirect(lo, hi);
    autoSetMin_ = lo;
    autoSetMax_ = hi;
    autoScrollArmed_ = true;
}

void TimeSeriesChart::Render() {
    if (!IsVisible())
        return;
    ImGui::PushID(GetName().c_str());

    frameCounter_ += ImGui::GetIO().DeltaTime;

    ImPlotFlags plotFlags =
        (crosshair_ ? ImPlotFlags_Crosshairs : 0) | (legend_ ? 0 : ImPlotFlags_NoLegend);

    // ── Background / border / grid colors ────────────────────────────────
    // When themeBackground_ is on, follow the active ImGui theme palette so the
    // chart blends with the surrounding UI; otherwise use fixed dark colors.
    ImVec4 bgCol, borderCol, gridCol;
    if (themeBackground_) {
        bgCol = ImGui::GetStyleColorVec4(ImGuiCol_ChildBg);
        borderCol = ImGui::GetStyleColorVec4(ImGuiCol_Border);
        gridCol = ImGui::GetStyleColorVec4(ImGuiCol_Separator);
        gridCol.w *= 0.6f; // softer grid lines
    } else {
        bgCol = ImGui::ColorConvertU32ToFloat4(IM_COL32(20, 20, 28, 255));
        borderCol = ImGui::ColorConvertU32ToFloat4(IM_COL32(50, 50, 60, 255));
        gridCol = ImGui::ColorConvertU32ToFloat4(gridColor_);
    }
    ImPlot::PushStyleColor(ImPlotCol_PlotBg, bgCol);
    ImPlot::PushStyleColor(ImPlotCol_PlotBorder, borderCol);
    ImPlot::PushStyleColor(ImPlotCol_AxisGrid, gridCol);
    // Semi-transparent legend panel: a slightly darker, translucent version of the
    // plot background so the legend floats over the series without fully hiding them.
    ImPlot::PushStyleColor(ImPlotCol_LegendBg,
                           ImVec4(bgCol.x * 0.85f, bgCol.y * 0.85f, bgCol.z * 0.85f, 0.60f));

    // One-frame keyboard requests from the previous frame (Home = re-fit).
    if (fitPending_) {
        ImPlot::SetNextAxesToFit();
        fitPending_ = false;
    }

    bool plotHovered = false;
    bool plotFocused = false;
    ImVec2 plotRectMin, plotRectMax;
        if (ImPlot::BeginPlot(GetName().c_str(), ImVec2(-1, -1), plotFlags)) {
            // X range as the previous frame left it, user pan/zoom included (ImPlot applies
            // input to the axis range inside EndPlot). Captured before any Setup call: the
            // public getters lock the setup phase, and the keyboard override / follow window
            // written below overwrite the range. Auto-scroll classifies user input from it.
            const ImPlotRange& incomingX =
                ImPlot::GetCurrentContext()->CurrentPlot->Axes[ImAxis_X1].Range;
            const double inXMin = incomingX.Min, inXMax = incomingX.Max;
            // The plot frame is the last-added item here — capture nav focus + rect
            // for the keyboard layer and the focus ring.
            plotFocused = ImGui::IsItemFocused();
        const ImGuiID plotId = ImGui::GetItemID();
        plotRectMin = ImGui::GetItemRectMin();
        plotRectMax = ImGui::GetItemRectMax();
        if (plotFocused) {
            // Own the arrows while focused so nav doesn't move focus away —
            // they pan/zoom the viewport instead (keyboard parity with drag/wheel).
            ImGui::SetKeyOwner(ImGuiKey_LeftArrow, plotId);
            ImGui::SetKeyOwner(ImGuiKey_RightArrow, plotId);
            ImGui::SetKeyOwner(ImGuiKey_UpArrow, plotId);
            ImGui::SetKeyOwner(ImGuiKey_DownArrow, plotId);
        }

        // ── Axis labels ───────────────────────────────────────────────
        if (!xLabel_.empty())
            ImPlot::SetupAxis(ImAxis_X1, xLabel_.c_str());
        // (Y axis label handled in the AutoFit+RangeFit SetupAxis call below)
        if (std::any_of(series_.begin(), series_.end(),
                        [](const auto& s) { return s.def.yAxisId == 3; })) {
            ImPlot::SetupAxis(ImAxis_Y3, yLabel_.empty() ? nullptr : yLabel_.c_str());
        }
        if (xAxisFmt_) {
            ImPlot::SetupAxisFormat(
                ImAxis_X1,
                [](double value, char* buff, int size, void* data) -> int {
                    auto* fn = static_cast<std::function<int(double, char*, int, void*)>*>(data);
                    return (*fn)(value, buff, size, nullptr);
                },
                &xAxisFmt_);
        }
        // X axis: lock once (preserves user zoom/pan)
        if (xRangeSet_)
            ImPlot::SetupAxisLimits(ImAxis_X1, xMin_, xMax_, ImPlotCond_Once);
        else
            ImPlot::SetupAxisLimits(ImAxis_X1, 0, frameCounter_ > 0 ? frameCounter_ : 1,
                                    ImPlotCond_Once);
        // Apply a keyboard pan/zoom computed last frame (one-frame override, the
        // same mechanism as the min-span floor below).
        const bool kbLimPending = xLimPending_;
        if (xLimPending_) {
            ImPlot::SetupAxisLimits(ImAxis_X1, pendXMin_, pendXMax_, ImPlotCond_Always);
            xLimPending_ = false;
        }
        // Follow-the-latest scrolling. A keyboard pan/zoom requested for this frame is
        // user input too: let it land unopposed, and the next frame classifies it (pan →
        // pause, zoom → adopt the width) exactly like a mouse gesture.
        if (autoScroll_)
            ApplyAutoScroll(inXMin, inXMax, kbLimPending);
        // Explicit X tick step — keyed off the *visible* X window cached from the
        // previous frame (lastXMin_/lastXMax_), so after pan/zoom the ticks follow the
        // view instead of marching off it. Same guards as the Y ticks (budget + multiply).
        if (xTickSpacing_ > 0.0 && lastXMax_ > lastXMin_) {
            if (sessionTicksOn_ && sessionAxis_.has_value())
                xTickBuf_ = MakeSessionTicks(*sessionAxis_, lastXMin_, lastXMax_,
                                             xTickSpacing_, kMaxXTicks);
            else
                xTickBuf_ = MakeTicks(lastXMin_, lastXMax_, xTickSpacing_, kMaxXTicks);
            if (!xTickBuf_.empty())
                ImPlot::SetupAxisTicks(ImAxis_X1, xTickBuf_.data(), (int) xTickBuf_.size());
        }

        // Y axis behavior:
        //  • auto-fit + range-fit (default): Y rescales to data inside the visible
        //    X viewport only — zooming/panning X reshapes Y to the visible window.
        //  • auto-fit only: Y fits the entire dataset regardless of X zoom.
        //  • manual: honor the user-supplied [yMin_, yMax_] (set once, still zoomable).
        const char* yLabel = yLabel_.empty() ? nullptr : yLabel_.c_str();
        // Legend-toggled items must not drive the Y range: the axis is there to read the
        // lines that are on screen, so a series (or reference line) the user hid by
        // clicking its legend entry is left out of every fit below. ImPlot's own item
        // fit already skipped hidden items; the widget's range math did not, so hiding an
        // outlier left the axis stretched by a line nobody could see.
        //
        // The state lives in legendHidden_ / refHidden_, read back after each plot call
        // (see the series loop below): ImPlot scopes item IDs to an ImGui ID it pushes
        // when the setup phase finishes, so ImPlot::GetItem(label) only resolves *after*
        // a plot call — not here, where the fit has to run before the setup is locked.
        // A legend click is handled inside EndPlot, so it reaches the fit one frame
        // after the line disappears (two frames after the click): invisible at frame rate.
        legendHidden_.resize(series_.size(), 0);
        refHidden_.resize(refLines_.size(), 0);
        bool anyHidden = false;
        for (char h : legendHidden_)
            anyHidden = anyHidden || h != 0;
        for (char h : refHidden_)
            anyHidden = anyHidden || h != 0;
        // Min-span floor: if auto-fitting and the data inside the visible X window
        // (cached from the previous frame) spans less than minYSpan_, pin the Y axis
        // to exactly minYSpan_ centered on the data so a near-flat series isn't blown
        // up into full-height noise. Otherwise fall back to normal auto-fit.
        bool minSpanApplied = false;
        if (yAutoFit_ && minYSpan_ > 0.0) {
            double lo = 1e300, hi = -1e300;
            for (size_t i = 0; i < series_.size(); ++i) {
                if (legendHidden_[i])
                    continue;
                for (auto& [ts, v] : series_[i].points)
                    if (ts >= lastXMin_ && ts <= lastXMax_) {
                        lo = std::min(lo, (double) v);
                        hi = std::max(hi, (double) v);
                    }
            }
            if (lo <= hi && (hi - lo) < minYSpan_) {
                double mid = 0.5 * (lo + hi);
                ImPlot::SetupAxis(ImAxis_Y1, yLabel);
                ImPlot::SetupAxisLimits(ImAxis_Y1, mid - minYSpan_ * 0.5, mid + minYSpan_ * 0.5,
                                        ImPlotCond_Always);
                minSpanApplied = true;
            }
        }
        if (!minSpanApplied) {
            if (yAutoFit_) {
                // Padded fit (2026-07-22 user spec): Y range = [min·(1−r), max·(1+r)]
                // instead of ImPlot's border-hugging AutoFit. Scope matches the old
                // behavior: with RangeFit only the visible X window participates;
                // reference lines (thresholds) are included because PlotInfLines used
                // to register them with ImPlot's fitter — dropping them would push
                // e.g. the FSA alarm line off-screen exactly when price approaches it.
                double lo = 1e300, hi = -1e300;
                if (yPadRatio_ > 0.0) {
                    for (size_t i = 0; i < series_.size(); ++i) {
                        if (series_[i].def.yAxisId == 3)
                            continue;   // Y3 series must not drive the Y1 range
                        if (legendHidden_[i])
                            continue;
                        for (auto& [ts, v] : series_[i].points) {
                            if (yRangeFit_ && (ts < lastXMin_ || ts > lastXMax_))
                                continue;
                            lo = std::min(lo, (double) v);
                            hi = std::max(hi, (double) v);
                        }
                    }
                    for (size_t i = 0; i < refLines_.size(); ++i) {
                        if (refHidden_[i])
                            continue;
                        lo = std::min(lo, refLines_[i].value);
                        hi = std::max(hi, refLines_[i].value);
                    }
                }
                const bool haveVisible = lo <= hi;
                if (yPadRatio_ > 0.0 && haveVisible) {
                    // Sign-aware outward padding — math lives in PadRange() (header)
                    // so the tests pin positive/negative/cross-zero/flat-at-zero.
                    auto [plo, phi] = PadRange(lo, hi, yPadRatio_);
                    ImPlot::SetupAxis(ImAxis_Y1, yLabel);
                    ImPlot::SetupAxisLimits(ImAxis_Y1, plo, phi, ImPlotCond_Always);
                } else if (!haveVisible && anyHidden && lastYMax_ > lastYMin_) {
                    // Nothing visible left — the user hid every line. Keep the range they
                    // were just looking at instead of snapping to ImPlot's empty auto-fit,
                    // so re-showing a line brings the axis back to a familiar place.
                    ImPlot::SetupAxis(ImAxis_Y1, yLabel);
                    ImPlot::SetupAxisLimits(ImAxis_Y1, lastYMin_, lastYMax_, ImPlotCond_Always);
                } else {
                    // No data yet (or padding disabled): keep the legacy AutoFit flags
                    // so an empty chart renders exactly as before.
                    ImPlotAxisFlags yFlags = ImPlotAxisFlags_AutoFit;
                    if (yRangeFit_)
                        yFlags |= ImPlotAxisFlags_RangeFit;
                    ImPlot::SetupAxis(ImAxis_Y1, yLabel, yFlags);
                }
            } else {
                ImPlot::SetupAxis(ImAxis_Y1, yLabel);
                // Once = "seed the range, then let the user zoom/pan freely" (the default,
                // and what most manual-range callers want).
                // Always = "hold this range every frame" — for callers that need the axis
                // height to actually stay put. Once is subtly wrong for them: ImPlot only
                // honours it the first time a given plot ID is set up, so re-setting the
                // range later (a toggle being switched on, the value being edited) does
                // nothing, and the same chart rendered inside a *different* window — a new
                // ID scope — silently behaves differently from the docked one.
                // Three ways to drive a manual range, and the difference matters:
                //  • locked  → Always: hold [yMin_,yMax_] every frame. The axis cannot be
                //    panned or zoomed — every drag snaps back next frame.
                //  • pending → Always for exactly ONE frame: apply the newly requested
                //    range, then stop forcing so the user owns the axis from then on.
                //    This is what a "set the height, then let me drag around" control
                //    wants, and it is the default because plain Once is a trap:
                //    ImPlot honours Once only the first time a plot ID is set up, so a
                //    range set later (a checkbox switched on, a value edited) silently
                //    did nothing — and the same chart in another window, being a new ID
                //    scope, behaved differently from the docked one.
                //  • neither → don't touch the limits at all; whatever the user dragged
                //    to persists.
                if (yRangeLocked_ || yRangeApplyPending_) {
                    ImPlot::SetupAxisLimits(ImAxis_Y1, yMin_, yMax_, ImPlotCond_Always);
                    yRangeApplyPending_ = false;
                }
                // Explicit tick step (e.g. "label every 2 units"). Keyed off the range the
                // user is ACTUALLY looking at (cached last frame), not the one last
                // requested — after a pan/zoom those differ, and ticks built from the
                // request would sit outside the view.
                const double tickLo = (lastYMax_ > lastYMin_) ? lastYMin_ : yMin_;
                const double tickHi = (lastYMax_ > lastYMin_) ? lastYMax_ : yMax_;
                if (yTickSpacing_ > 0.0 && tickHi > tickLo) {
                    const double step = yTickSpacing_;
                    const double lo = std::ceil(tickLo / step) * step;
                    // Count first, emit second: a step of 1 over a range of 100000 would
                    // otherwise push 100k labels through ImPlot and hang the frame. Over
                    // budget = fall back to automatic ticks; a black smear of overlapping
                    // labels would be no more useful than the wrong step.
                    const double spanTicks = (tickHi - lo) / step;
                    if (spanTicks >= 0.0 && spanTicks < (double) kMaxYTicks) {
                        yTickBuf_.clear();
                        // Multiply rather than accumulate: `v += step` drifts over hundreds
                        // of iterations and the labels stop landing on round numbers.
                        for (int i = 0; i <= (int) spanTicks; ++i)
                            yTickBuf_.push_back(lo + step * i);
                        if (!yTickBuf_.empty())
                            ImPlot::SetupAxisTicks(ImAxis_Y1, yTickBuf_.data(),
                                                   (int) yTickBuf_.size());
                    }
                }
            }
        }

        // ── Legend ────────────────────────────────────────────────────
        // Use ImPlot's built-in in-plot legend. ImPlot legends are draggable
        // out of the box: the user can click-drag the legend box to reposition
        // it anywhere inside the plot (it snaps to the nearest edge/corner).
        // Default to the top-right corner.
        if (legend_)
            ImPlot::SetupLegend(ImPlotLocation_NorthEast, ImPlotLegendFlags_None);

        // ── Plot each series ──────────────────────────────────────────
        latestRows_.clear();
        for (size_t si = 0; si < series_.size(); ++si) {
            auto& s = series_[si];
            // Readout row for this series — visible series only (hidden ones are left
            // out, same rule as the fit); a series without points still gets a "--" row.
            const bool hasRow = latestValues_ && !legendHidden_[si];
            if (hasRow) {
                LatestValue row;
                row.label = s.def.label;
                row.color = s.def.color;
                double x = 0.0;
                float v = 0.0f;
                if (LatestPoint(s.points, x, v)) {
                    row.hasValue = true;
                    row.value = v;
                }
                latestRows_.push_back(std::move(row));
            }
            if (s.points.empty())
                continue;

            // Extract x/y vectors. PlotLine connects points in array order, so for a
            // time series the points MUST be X-monotonic — otherwise out-of-order
            // inserts (e.g. live ticks recorded before a multi-packet history backfill
            // arrives) draw a spurious straight segment jumping back across the plot.
            // Sort by X (timestamp) defensively; for already-ordered live data this is
            // a near-noop on a small, mostly-sorted buffer.
            std::vector<std::pair<double, double>> pts(s.points.begin(), s.points.end());
            std::sort(pts.begin(), pts.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
            std::vector<double> xs, ys;
            xs.reserve(pts.size());
            ys.reserve(pts.size());
            for (auto& [ts, v] : pts) {
                xs.push_back(ts);
                ys.push_back(v);
            }

            ImPlot::SetAxis(s.def.yAxisId == 3 ? ImAxis_Y3 : ImAxis_Y1);
            // A styled series — colour and width — goes to the plot as the per-call spec:
            // ImPlot v1.0 has no SetNextLineStyle any more. Unstyled series keep ImPlot's
            // automatic colour, which is what every series got before `styled` existed
            // (the migration had dropped series styling; only the reference lines kept it).
            ImPlotSpec spec;
            if (s.def.styled) {
                spec.LineColor = ImGui::ColorConvertU32ToFloat4(s.def.color);
                spec.LineWeight = (s.def.lineWeight > 0.0f) ? s.def.lineWeight : 1.0f;
            }
            ImPlot::PlotLine(s.def.label.c_str(), xs.data(), ys.data(), (int) xs.size(), spec);
            // Read the legend state back for the next frame's fit and readout (see the
            // fit block for why this cannot be looked up before the setup is locked).
            const ImPlotItem* item = ImPlot::GetItem(s.def.label.c_str());
            legendHidden_[si] = (item && !item->Show) ? 1 : 0;
            // The readout swatch shows the colour the line was actually drawn in, the
            // auto colour included, so it always matches the legend.
            if (hasRow && item) latestRows_.back().color = item->Color;
        }

        for (size_t i = 0; i < refLines_.size(); ++i) {
            auto& line = refLines_[i];
            ImPlot::SetAxis(ImAxis_Y1);
            // implot 1.0 removed ImPlotCol_Line / SetNextLineStyle; set the item's
            // line colour via the per-call ImPlotSpec instead.
            ImPlotSpec spec;
            spec.LineColor = ImGui::ColorConvertU32ToFloat4(line.color);
            ImPlot::PlotInfLines(line.label.c_str(), &line.value, 1, spec);
            const ImPlotItem* item = ImPlot::GetItem(line.label.c_str());
            refHidden_[i] = (item && !item->Show) ? 1 : 0;
        }

        plotHovered = ImPlot::IsPlotHovered();
        // Cache the current visible X window so next frame's min-span Y fit only
        // considers points the user can actually see (honors pan/zoom).
        ImPlotRect lim = ImPlot::GetPlotLimits(ImAxis_X1, ImAxis_Y1);
        lastXMin_ = lim.X.Min;
        lastXMax_ = lim.X.Max;

        // Latest-values readout: after the series, so it floats over them; before
        // EndPlot, so what ImPlot appends there (legend, axes, annotations) stays on top.
        if (latestValues_)
            DrawLatestValues();

        // ── Keyboard pan/zoom + value readout (plot nav-focused) ─────────
        if (plotFocused) {
            const double span = lim.X.Max - lim.X.Min;
            const bool ctrl = ImGui::GetIO().KeyCtrl;
            if (ctrl && crosshairFmt_) {
                // Ctrl+Left/Right: step the keyboard cursor across the primary
                // series' data points for an exact-value readout (below).
                if (!series_.empty() && !series_[0].points.empty()) {
                    const auto& pts = series_[0].points;
                    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
                        kbCursorActive_ = true;
                        double next = kbCursorX_;
                        for (auto& [ts, v] : pts)
                            if (ts > kbCursorX_ && (next <= kbCursorX_ || ts < next))
                                next = ts;
                        kbCursorX_ = next > kbCursorX_ ? next : kbCursorX_;
                    }
                    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
                        kbCursorActive_ = true;
                        double prev = kbCursorX_;
                        for (auto& [ts, v] : pts)
                            if (ts < kbCursorX_ && (prev >= kbCursorX_ || ts > prev))
                                prev = ts;
                        kbCursorX_ = prev < kbCursorX_ ? prev : kbCursorX_;
                    }
                    if (kbCursorActive_ && kbCursorX_ == 0.0 && !pts.empty())
                        kbCursorX_ = pts.front().first;
                }
            } else {
                // Left/Right pan 10% of the visible span; Up/Down zoom ±10%
                // about the centre; Home re-fits both axes.
                // Note: keyboard pan/zoom is intentionally NOT gated by any flag —
                // the old SetPanEnabled/SetZoomEnabled were deprecated as no-ops
                // (2026-08-10, they never gated ImPlot's mouse input), so keyboard
                // navigation simply always works while the plot has focus.
                double shift = 0.0;
                if (ImGui::IsKeyPressed(ImGuiKey_RightArrow))
                    shift += span * 0.1;
                if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow))
                    shift -= span * 0.1;
                if (shift != 0.0) {
                    pendXMin_ = lim.X.Min + shift;
                    pendXMax_ = lim.X.Max + shift;
                    xLimPending_ = true;
                }
                double zoom = 0.0;
                if (ImGui::IsKeyPressed(ImGuiKey_UpArrow))
                    zoom = -0.1; // zoom in
                if (ImGui::IsKeyPressed(ImGuiKey_DownArrow))
                    zoom = 0.1; // zoom out
                if (zoom != 0.0) {
                    const double mid = 0.5 * (lim.X.Min + lim.X.Max);
                    const double half = 0.5 * span * (1.0 + zoom);
                    pendXMin_ = mid - half;
                    pendXMax_ = mid + half;
                    xLimPending_ = true;
                }
            }
            if (ImGui::IsKeyPressed(ImGuiKey_Home))
                fitPending_ = true;
            if (ImGui::IsKeyPressed(ImGuiKey_Escape))
                kbCursorActive_ = false;
        }

        // Exact-value readout at the keyboard cursor (crosshair parity for
        // keyboard users): a tag on the X axis plus an annotation with the same
        // formatted text the hover tooltip shows.
        if (kbCursorActive_ && crosshairFmt_) {
            std::vector<double> values;
            for (auto& s : series_) {
                if (s.points.empty()) {
                    values.push_back(0);
                    continue;
                }
                double best = s.points[0].second;
                double bestDist = std::abs(s.points[0].first - kbCursorX_);
                for (auto& [ts, v] : s.points) {
                    double d = std::abs(ts - kbCursorX_);
                    if (d < bestDist) {
                        bestDist = d;
                        best = v;
                    }
                }
                values.push_back(best);
            }
            const std::string tip = crosshairFmt_(kbCursorX_, values);
            const ImVec4 accent = ImGui::GetStyleColorVec4(ImGuiCol_NavCursor);
            ImPlot::TagX(kbCursorX_, accent, "%s", "");
            ImPlot::Annotation(kbCursorX_, 0.5 * (lim.Y.Min + lim.Y.Max), accent, ImVec2(10, 0),
                               true, "%s", tip.c_str());
        }

        // Hover readout — moved inside the plot scope: IsPlotHovered/
        // GetPlotMousePos are only valid between BeginPlot and EndPlot (the old
        // post-EndPlot call was an API misuse hidden by short-circuiting).
        if (crosshairFmt_ && plotHovered) {
            ImPlotPoint mouse = ImPlot::GetPlotMousePos();
            std::vector<double> values;
            for (auto& s : series_) {
                if (s.points.empty()) {
                    values.push_back(0);
                    continue;
                }
                double best = s.points[0].second;
                double bestDist = std::abs(s.points[0].first - mouse.x);
                for (auto& [ts, v] : s.points) {
                    double d = std::abs(ts - mouse.x);
                    if (d < bestDist) {
                        bestDist = d;
                        best = v;
                    }
                }
                values.push_back(best);
            }
            std::string tip = crosshairFmt_(mouse.x, values);
            ImGui::SetTooltip("%s", tip.c_str());
        }

        // Same for Y: the *actual* range after auto-fit / the user's pan+zoom. Explicit
        // tick generation keys off this rather than the requested [yMin_, yMax_] — once
        // the user drags the axis those two diverge, and ticks computed from the request
        // would march off the visible range and disappear.
        lastYMin_ = lim.Y.Min;
        lastYMax_ = lim.Y.Max;

        // ── [YSPANLOCK-20260810] 固定高度 = 跨度钉死，但仍可平移 ───────────────
        // 「固定纵轴」的语义是 *高度* 固定；平移允许、缩放不允许。ImPlot 没有
        // 「只禁缩放不禁平移」的轴标志(Lock 系列会把平移一起锁掉)。本控件曾经有一对
        // panEnabled_/zoomEnabled_ 看着像输入开关，其实只映射到 NoMenus、算完还被
        // (void) 掉——2026-08-10 已删除，别再去找它们——所以只能在这里按结果纠偏：
        //   平移只改中心、不改跨度 → 不触发；
        //   滚轮/框选缩放改了跨度 → 下一帧按当前中心把跨度拉回去。
        // 代价是缩放会有一帧的回弹，这正是「固定就是固定」该有的手感。
        if (ySpanLock_ > 0.0 && lastYMax_ > lastYMin_) {
            const auto fixed = RestoreSpan(lastYMin_, lastYMax_, ySpanLock_);
            if (fixed.first != lastYMin_ || fixed.second != lastYMax_) {
                yMin_ = fixed.first;
                yMax_ = fixed.second;
                yRangeApplyPending_ = true;   // 下一帧 SetupAxisLimits(..., Always) 生效
            }
        }
        ImPlot::EndPlot();
    }
    ImPlot::PopStyleColor(4);

    // Visible focus ring: ImPlot draws no nav highlight, so a keyboard user
    // otherwise cannot tell the plot has focus.
    if (plotFocused)
        ImGui::GetWindowDrawList()->AddRect(plotRectMin, plotRectMax,
                                            ImGui::GetColorU32(ImGuiCol_NavCursor), 0.f, 0, 2.f);

    // ImPlotFlags_Crosshairs draws the guide lines but also sets the OS cursor to
    // None (hiding it). Restore the arrow while hovering so the user keeps both the
    // crosshair lines AND a visible cursor. SetMouseCursor here wins because it runs
    // after ImPlot's EndPlot for this frame.
    if (crosshair_ && plotHovered)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);

    // NOTE: the legend is now rendered by ImPlot inside the plot (draggable);
    // the old static bottom legend strip was removed in favor of it.
    ImGui::PopID();
}

} // namespace unigui
