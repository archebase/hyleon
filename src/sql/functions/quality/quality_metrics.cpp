#include "hyleon/sql/functions/quality_metrics.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <numbers>
#include <span>
#include <vector>

#include "hyleon/media/camera_geometry.hpp"
#include "hyleon/sql/functions/series_metrics.hpp"

using namespace ::duckdb;
using namespace hyleon::media;

namespace hyleon::sql {
namespace {

double Median(const std::vector<double>& values) {
  std::vector<double> finite;
  finite.reserve(values.size());
  for (double const v : values) {
    if (std::isfinite(v)) {
      finite.push_back(v);
    }
  }
  return Quantile(finite, 0.5);
}

std::span<const double> Node(const std::vector<double>& keypoints, size_t frame, size_t node) {
  return std::span(keypoints).subspan(frame * 63 + node * 3, 3);
}

double NodeDist(std::span<const double> a, std::span<const double> b) {
  return hyleon::media::Norm3(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
}

bool ValidFrameStep(double dt) {
  return dt > 0.0 && dt <= kMaxDt;
}

struct SegmentRows {
  const std::vector<double>* keypoints;
  std::vector<HandSmoothnessRow>* out;
  size_t start;
  size_t count;
};

void FillBoneChanges(const SegmentRows& segment) {
  const std::vector<double>& keypoints = *segment.keypoints;
  std::vector<HandSmoothnessRow>& out = *segment.out;
  const size_t start = segment.start;
  const size_t count = segment.count;
  const auto edges = std::span(kHandEdges);
  std::vector<double> prev_bone(20, kNan);
  for (size_t k = 0; k < count; k++) {
    if (k > 0) {
      double bone_max = 0.0;
      double bone_sum = 0.0;
      int counted = 0;
      for (size_t b = 0; b < 20; b++) {
        double const len = NodeDist(Node(keypoints, start + k, edges[b][0]),
                                    Node(keypoints, start + k, edges[b][1]));
        if (std::isfinite(prev_bone[b]) && prev_bone[b] > 1e-12) {
          double const rel = std::abs(len - prev_bone[b]) / prev_bone[b];
          bone_max = std::max(bone_max, rel);
          bone_sum += rel;
          counted++;
        }
        prev_bone[b] = len;
      }
      out[start + k].bone_max_change = bone_max;
      out[start + k].bone_mean_change = (counted != 0) ? bone_sum / counted : kNan;
    } else {
      for (size_t b = 0; b < 20; b++) {
        prev_bone[b] = NodeDist(Node(keypoints, start + k, edges[b][0]),
                                Node(keypoints, start + k, edges[b][1]));
      }
    }
  }
}

void FillResiduals(const SegmentRows& segment, const std::vector<double>& dt, double scale_ref) {
  const std::vector<double>& keypoints = *segment.keypoints;
  std::vector<HandSmoothnessRow>& out = *segment.out;
  const size_t start = segment.start;
  const size_t count = segment.count;
  for (size_t k = 0; k + 2 < count; k++) {
    const double r = dt[k + 1] / dt[k];
    const double dt2 = dt[k + 1] * dt[k + 1];
    const auto w0 = Node(keypoints, start + k, 0);
    const auto w1 = Node(keypoints, start + k + 1, 0);
    const auto w2 = Node(keypoints, start + k + 2, 0);
    double e_max = 0.0;
    double e_sum = 0.0;
    double wrist_e = kNan;
    double shape_sum = 0.0;
    std::array<double, 3> abnormal = {0.0, 0.0, 0.0};
    for (size_t node = 0; node < 21; node++) {
      const auto p0 = Node(keypoints, start + k, node);
      const auto p1 = Node(keypoints, start + k + 1, node);
      const auto p2 = Node(keypoints, start + k + 2, node);
      std::array<double, 3> const pred = {p1[0] + r * (p1[0] - p0[0]), p1[1] + r * (p1[1] - p0[1]),
                                          p1[2] + r * (p1[2] - p0[2])};
      double const e =
          hyleon::media::Norm3(p2[0] - pred[0], p2[1] - pred[1], p2[2] - pred[2]) / scale_ref;
      e_max = std::max(e_max, e);
      e_sum += e;
      if (node == 0) {
        wrist_e = e;
      } else {
        std::array<double, 3> const h0 = {p0[0] - w0[0], p0[1] - w0[1], p0[2] - w0[2]};
        std::array<double, 3> const h1 = {p1[0] - w1[0], p1[1] - w1[1], p1[2] - w1[2]};
        std::array<double, 3> const h2 = {p2[0] - w2[0], p2[1] - w2[1], p2[2] - w2[2]};
        std::array<double, 3> const hpred = {
            h1[0] + r * (h1[0] - h0[0]), h1[1] + r * (h1[1] - h0[1]), h1[2] + r * (h1[2] - h0[2])};
        shape_sum +=
            hyleon::media::Norm3(h2[0] - hpred[0], h2[1] - hpred[1], h2[2] - hpred[2]) / scale_ref;
      }
      if (e > 0.15) {
        abnormal[0] += 1.0;
      }
      if (e > 0.30) {
        abnormal[1] += 1.0;
      }
      if (e > 0.60) {
        abnormal[2] += 1.0;
      }
    }
    auto& row = out[start + k + 2];
    row.max_residual = e_max;
    row.mean_residual = e_sum / 21.0;
    row.max_accel = e_max / dt2;
    row.wrist_jump = wrist_e;
    row.shape_jump = shape_sum / 20.0;
    row.abnormal_015 = abnormal[0] / 21.0;
    row.abnormal_030 = abnormal[1] / 21.0;
    row.abnormal_060 = abnormal[2] / 21.0;
  }
}

void FillHandStepMetrics(const SegmentRows& segment, const std::vector<double>& timestamps,
                         double scale_ref, std::vector<double>& dt,
                         std::vector<std::array<double, 63>>& vvec) {
  const std::vector<double>& keypoints = *segment.keypoints;
  std::vector<HandSmoothnessRow>& out = *segment.out;
  const size_t start = segment.start;
  const size_t count = segment.count;
  for (size_t k = 0; k + 1 < count; k++) {
    dt[k] = timestamps[start + k + 1] - timestamps[start + k];
    double step_max = 0.0;
    double speed_max = 0.0;
    for (size_t node = 0; node < 21; node++) {
      const auto a = Node(keypoints, start + k, node);
      const auto b = Node(keypoints, start + k + 1, node);
      std::array<double, 3> const d = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
      step_max = std::max(step_max, hyleon::media::Norm3(d[0], d[1], d[2]) / scale_ref);
      speed_max = std::max(speed_max, hyleon::media::Norm3(d[0], d[1], d[2]) / dt[k]);
      vvec[k].at(node * 3 + 0) = d[0] / dt[k];
      vvec[k].at(node * 3 + 1) = d[1] / dt[k];
      vvec[k].at(node * 3 + 2) = d[2] / dt[k];
    }
    out[start + k + 1].max_step = step_max;
    out[start + k + 1].max_speed = speed_max;
  }
}

void FillHandReversalRatios(const SegmentRows& segment,
                            const std::vector<std::array<double, 63>>& vvec) {
  std::vector<HandSmoothnessRow>& out = *segment.out;
  const size_t start = segment.start;
  const size_t count = segment.count;
  for (size_t k = 0; k + 2 < count; k++) {
    double flips = 0.0;
    for (size_t node = 0; node < 21; node++) {
      const auto a = std::span(vvec[k]).subspan(node * 3, 3);
      const auto b = std::span(vvec[k + 1]).subspan(node * 3, 3);
      double const dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
      if (dot < 0 && hyleon::media::Norm3(a[0], a[1], a[2]) > kReversalSpeed &&
          hyleon::media::Norm3(b[0], b[1], b[2]) > kReversalSpeed) {
        flips += 1.0;
      }
    }
    out[start + k + 2].reversal_ratio = flips / 21.0;
  }
}

void FillHandRecovery(const SegmentRows& segment, const std::vector<double>& dt) {
  const std::vector<double>& keypoints = *segment.keypoints;
  std::vector<HandSmoothnessRow>& out = *segment.out;
  const size_t start = segment.start;
  const size_t count = segment.count;
  for (size_t k = 0; k + 3 < count; k++) {
    size_t star = 0;
    double best = -1.0;
    for (size_t node = 0; node < 21; node++) {
      const auto p0 = Node(keypoints, start + k, node);
      const auto p1 = Node(keypoints, start + k + 1, node);
      const auto p2 = Node(keypoints, start + k + 2, node);
      double const r = dt[k + 1] / dt[k];
      std::array<double, 3> const pred = {p1[0] + r * (p1[0] - p0[0]), p1[1] + r * (p1[1] - p0[1]),
                                          p1[2] + r * (p1[2] - p0[2])};
      double const e = hyleon::media::Norm3(p2[0] - pred[0], p2[1] - pred[1], p2[2] - pred[2]);
      if (e > best) {
        best = e;
        star = node;
      }
    }
    size_t const prev_idx = start + k + 1;
    size_t const star_idx = start + k + 2;
    size_t const next_idx = start + k + 3;
    double const amp = NodeDist(Node(keypoints, star_idx, star), Node(keypoints, prev_idx, star));
    double const back = NodeDist(Node(keypoints, next_idx, star), Node(keypoints, prev_idx, star));
    out[start + k + 2].recovery = back / (amp + 1e-9);
  }
}

}

std::vector<bool> HandFiniteFrames(const std::vector<double>& timestamps,
                                   const std::vector<double>& keypoints,
                                   const std::vector<bool>& valid) {
  const size_t n = timestamps.size();
  const size_t frames = keypoints.size() / 63;
  std::vector<bool> ok(n, false);
  for (size_t i = 0; i < n; i++) {
    if (i >= frames || (i < valid.size() && !valid[i]) || !std::isfinite(timestamps[i])) {
      continue;
    }
    bool finite = true;
    for (size_t c = 0; c < 63; c++) {
      if (!std::isfinite(keypoints[i * 63 + c])) {
        finite = false;
        break;
      }
    }
    ok[i] = finite;
  }
  return ok;
}

std::vector<double> HandFrameScales(const std::vector<double>& keypoints,
                                    const std::vector<bool>& ok) {
  const size_t n = ok.size();
  std::vector<double> scale(n, kNan);
  for (size_t i = 0; i < n; i++) {
    if (ok[i]) {
      scale[i] = NodeDist(Node(keypoints, i, 9), Node(keypoints, i, 0));
    }
  }
  return scale;
}

void FillScaleRatios(const std::vector<bool>& ok, const std::vector<double>& scale,
                     double scale_ref, std::vector<HandSmoothnessRow>& out) {
  for (size_t i = 0; i < ok.size(); i++) {
    if (ok[i] && scale_ref > 0) {
      out[i].scale_ratio = scale[i] / scale_ref;
    }
  }
}

void FillHandSegment(const std::vector<double>& timestamps, const SegmentRows& segment,
                     double scale_ref) {
  const size_t m = segment.count;
  std::vector<double> dt(m - 1);
  std::vector<std::array<double, 63>> vvec(m - 1);
  FillHandStepMetrics(segment, timestamps, scale_ref, dt, vvec);
  FillHandReversalRatios(segment, vvec);
  FillBoneChanges(segment);
  FillResiduals(segment, dt, scale_ref);
  if (m >= 4) {
    FillHandRecovery(segment, dt);
  }
}

void FillHandSegments(const std::vector<double>& timestamps, const std::vector<double>& keypoints,
                      const std::vector<bool>& ok, double scale_ref,
                      std::vector<HandSmoothnessRow>& out) {
  const size_t n = ok.size();
  size_t i = 0;
  while (i < n) {
    if (!ok[i]) {
      i++;
      continue;
    }
    size_t j = i + 1;
    while (j < n && ok[j] && ValidFrameStep(timestamps[j] - timestamps[j - 1])) {
      j++;
    }
    if (j - i >= 3 && scale_ref > 0) {
      const SegmentRows segment{&keypoints, &out, i, j - i};
      FillHandSegment(timestamps, segment, scale_ref);
    }
    i = j;
  }
}

std::vector<HandSmoothnessRow> HandSmoothness(const std::vector<double>& timestamps,
                                              const std::vector<double>& keypoints,
                                              const std::vector<bool>& valid) {
  const size_t n = timestamps.size();
  std::vector<HandSmoothnessRow> out(n);
  const std::vector<bool> ok = HandFiniteFrames(timestamps, keypoints, valid);
  const std::vector<double> scale = HandFrameScales(keypoints, ok);
  const double scale_ref = Median(scale);
  FillScaleRatios(ok, scale, scale_ref, out);
  FillHandSegments(timestamps, keypoints, ok, scale_ref, out);
  return out;
}

std::array<double, 9> QuatToMat(double x, double y, double z, double w) {
  double const scale =
      std::max(std::max(std::abs(x), std::abs(y)), std::max(std::abs(z), std::abs(w)));
  if (!(scale > 1e-12) || !std::isfinite(scale)) {
    return {kNan, kNan, kNan, kNan, kNan, kNan, kNan, kNan, kNan};
  }
  x /= scale;
  y /= scale;
  z /= scale;
  w /= scale;
  double const n = std::sqrt(x * x + y * y + z * z + w * w);
  x /= n;
  y /= n;
  z /= n;
  w /= n;
  return {1 - 2 * (y * y + z * z), 2 * (x * y - z * w),     2 * (x * z + y * w),
          2 * (x * y + z * w),     1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
          2 * (x * z - y * w),     2 * (y * z + x * w),     1 - 2 * (x * x + y * y)};
}

double RotAngleDeg(const std::array<double, 9>& R) {
  double const tr = R[0] + R[4] + R[8];
  double const c = std::clamp((tr - 1.0) / 2.0, -1.0, 1.0);
  return std::acos(c) * 180.0 / std::numbers::pi;
}

std::array<double, 9> RelRot(const std::array<double, 9>& A, const std::array<double, 9>& B) {
  std::array<double, 9> r{};
  for (int i = 0; i < 3; i++) {
    for (int j = 0; j < 3; j++) {
      r.at(i * 3 + j) = A.at(0 * 3 + i) * B.at(0 * 3 + j) + A.at(1 * 3 + i) * B.at(1 * 3 + j) +
                        A.at(2 * 3 + i) * B.at(2 * 3 + j);
    }
  }
  return r;
}

std::vector<TrajectorySmoothnessRow> TrajectorySmoothness(const std::vector<double>& timestamps,
                                                          const std::vector<double>& positions,
                                                          const std::vector<double>& quaternions) {
  const size_t n = timestamps.size();
  const size_t nf = positions.size() / 3;
  const size_t nq = quaternions.size() / 4;
  std::vector<TrajectorySmoothnessRow> out(n);

  std::vector<bool> ok(n, false);
  std::vector<std::array<double, 9>> R(n);
  for (size_t i = 0; i < n; i++) {
    bool finite = i < nf && i < nq && std::isfinite(timestamps[i]);
    for (size_t c = 0; finite && c < 3; c++) {
      finite = std::isfinite(positions[i * 3 + c]);
    }
    for (size_t c = 0; finite && c < 4; c++) {
      finite = std::isfinite(quaternions[i * 4 + c]);
    }
    ok[i] = finite;
    if (i < nq) {
      R[i] = QuatToMat(quaternions[i * 4], quaternions[i * 4 + 1], quaternions[i * 4 + 2],
                       quaternions[i * 4 + 3]);
    }
  }

  size_t i = 0;
  while (i < n) {
    if (!ok[i]) {
      i++;
      continue;
    }
    size_t j = i + 1;
    while (j < n && ok[j] && ValidFrameStep(timestamps[j] - timestamps[j - 1])) {
      j++;
    }
    const size_t m = j - i;
    if (m >= 2) {
      std::vector<double> dt(m - 1);
      std::vector<double> ang(m - 1);
      std::vector<std::array<double, 9>> dR(m - 1);
      for (size_t k = 0; k + 1 < m; k++) {
        dt[k] = timestamps[i + k + 1] - timestamps[i + k];
        const auto a = std::span(positions).subspan((i + k) * 3, 3);
        const auto b = std::span(positions).subspan((i + k + 1) * 3, 3);
        std::array<double, 3> const d = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        out[i + k + 1].speed = hyleon::media::Norm3(d[0], d[1], d[2]) / dt[k];
        dR[k] = RelRot(R[i + k], R[i + k + 1]);
        ang[k] = RotAngleDeg(dR[k]);
        out[i + k + 1].rot_deg = ang[k];
        out[i + k + 1].rot_rate_dps = ang[k] / dt[k];
      }
      for (size_t k = 0; k + 2 < m; k++) {
        out[i + k + 2].rot_jump_dps2 = std::abs(ang[k + 1] - ang[k]) / (dt[k + 1] * dt[k + 1]);
        auto eR = RelRot(dR[k], dR[k + 1]);
        out[i + k + 2].se3_rot_deg = RotAngleDeg(eR);
        const double r = dt[k + 1] / dt[k];
        const auto p0 = std::span(positions).subspan((i + k) * 3, 3);
        const auto p1 = std::span(positions).subspan((i + k + 1) * 3, 3);
        const auto p2 = std::span(positions).subspan((i + k + 2) * 3, 3);
        std::array<double, 3> const pred = {
            p1[0] + r * (p1[0] - p0[0]), p1[1] + r * (p1[1] - p0[1]), p1[2] + r * (p1[2] - p0[2])};
        double const e = hyleon::media::Norm3(p2[0] - pred[0], p2[1] - pred[1], p2[2] - pred[2]);
        out[i + k + 2].cv_jump = e;
        out[i + k + 2].cv_jump_accel = e / (dt[k + 1] * dt[k + 1]);
        out[i + k + 2].se3_trans = e;
      }
      if (m >= 4) {
        for (size_t k = 0; k + 3 < m; k++) {
          size_t const prev_idx = i + k + 1;
          size_t const star_idx = i + k + 2;
          size_t const next_idx = i + k + 3;
          const auto p_prev = std::span(positions).subspan(prev_idx * 3, 3);
          const auto p_star = std::span(positions).subspan(star_idx * 3, 3);
          const auto p_next = std::span(positions).subspan(next_idx * 3, 3);
          double const amp = hyleon::media::Norm3(p_star[0] - p_prev[0], p_star[1] - p_prev[1],
                                                  p_star[2] - p_prev[2]);
          double const back = hyleon::media::Norm3(p_next[0] - p_prev[0], p_next[1] - p_prev[1],
                                                   p_next[2] - p_prev[2]);
          out[i + k + 2].recovery = back / (amp + 1e-9);
        }
      }
    }
    i = j;
  }
  return out;
}

}
