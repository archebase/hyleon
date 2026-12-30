#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "duckdb/hyleon/media/camera_geometry.hpp"
namespace duckdb::hyleon::media {}
using namespace duckdb::hyleon::media;

namespace duckdb::hyleon::functions::stereo {

struct RectifyResult {
  std::array<double, 9> R1;
  std::array<double, 9> R2;
  std::array<double, 12> P1;
  std::array<double, 12> P2;
  std::array<double, 16> Q;
  double focal;
  double cx, cy;
};

inline double Norm3(double x, double y, double z) {
  return duckdb::hyleon::media::Norm3(x, y, z);
}

inline void AtB3(std::span<const double, 9> A, std::span<const double, 3> b,
                 std::span<double, 3> out) {
  for (int i = 0; i < 3; i++) {
    out[i] = A[0 * 3 + i] * b[0] + A[1 * 3 + i] * b[1] + A[2 * 3 + i] * b[2];
  }
}

inline void Mul33(std::span<const double, 9> A, std::span<const double, 9> B,
                  std::span<double, 9> C) {
  for (int i = 0; i < 3; i++) {
    for (int j = 0; j < 3; j++) {
      C[i * 3 + j] =
          A[i * 3 + 0] * B[0 * 3 + j] + A[i * 3 + 1] * B[1 * 3 + j] + A[i * 3 + 2] * B[2 * 3 + j];
    }
  }
}

inline void Cross3(std::span<const double, 3> a, std::span<const double, 3> b,
                   std::span<double, 3> c) {
  c[0] = a[1] * b[2] - a[2] * b[1];
  c[1] = a[2] * b[0] - a[0] * b[2];
  c[2] = a[0] * b[1] - a[1] * b[0];
}

inline double Det3(std::span<const double, 9> A) {
  return A[0] * (A[4] * A[8] - A[5] * A[7]) - A[1] * (A[3] * A[8] - A[5] * A[6]) +
         A[2] * (A[3] * A[7] - A[4] * A[6]);
}

struct StereoSize {
  int width = 0;
  int height = 0;
};

inline StereoSize MakeStereoSize(int width, int height) {
  return {width, height};
}

inline RectifyResult StereoRectifyPinhole(std::span<const double, 9> K1,
                                          std::span<const double, 9> K2,
                                          std::span<const double, 9> R,
                                          std::span<const double, 3> T, StereoSize size) {
  const int width = size.width;
  const int height = size.height;
  RectifyResult r{};
  duckdb::hyleon::media::RequireFiniteValues(std::span<const double>(K1.data(), 9),
                                             "the left intrinsics");
  duckdb::hyleon::media::RequireFiniteValues(std::span<const double>(K2.data(), 9),
                                             "the right intrinsics");
  duckdb::hyleon::media::RequireFiniteValues(std::span<const double>(R.data(), 9),
                                             "the relative rotation");
  duckdb::hyleon::media::RequireFiniteValues(std::span<const double>(T.data(), 3),
                                             "the relative translation");

  std::array<double, 3> RtT{};
  AtB3(R, T, RtT);
  std::array<double, 3> e1 = {-RtT[0], -RtT[1], -RtT[2]};
  double n = Norm3(e1[0], e1[1], e1[2]);
  if (!(n > 0.0)) {
    throw std::invalid_argument("the stereo baseline must be positive");
  }
  e1[0] /= n;
  e1[1] /= n;
  e1[2] /= n;

  std::array<double, 3> e2 = {-e1[1], e1[0], 0.0};
  const double dot = e2[0] * e1[0] + e2[1] * e1[1] + e2[2] * e1[2];
  e2[0] -= dot * e1[0];
  e2[1] -= dot * e1[1];
  e2[2] -= dot * e1[2];
  n = Norm3(e2[0], e2[1], e2[2]);
  if (!(n > 0.0)) {
    throw std::invalid_argument("the stereo baseline must not be parallel to the optical axis");
  }
  e2[0] /= n;
  e2[1] /= n;
  e2[2] /= n;

  std::array<double, 3> e3{};
  Cross3(e1, e2, e3);

  std::array<double, 9> Rrect = {e1[0], e1[1], e1[2], e2[0], e2[1], e2[2], e3[0], e3[1], e3[2]};

  for (int i = 0; i < 9; i++) {
    r.R1.at(static_cast<size_t>(i)) = Rrect.at(static_cast<size_t>(i));
  }
  std::array<double, 9> Rt{};
  duckdb::hyleon::media::Transpose3(R, Rt);
  Mul33(Rrect, Rt, r.R2);

  r.focal = 0.5 * (K1[0] + K2[0]);
  if (!(r.focal > 0.0)) {
    throw std::invalid_argument("the focal length must be positive");
  }
  r.cx = 0.5 * (width - 1);
  r.cy = 0.5 * (height - 1);
  const double f = r.focal;

  const double baseline = Norm3(T[0], T[1], T[2]);
  const double tx = -f * baseline;
  const std::array<double, 12> P1 = {f, 0, r.cx, 0, 0, f, r.cy, 0, 0, 0, 1, 0};
  const std::array<double, 12> P2 = {f, 0, r.cx, tx, 0, f, r.cy, 0, 0, 0, 1, 0};
  for (int i = 0; i < 12; i++) {
    r.P1.at(static_cast<size_t>(i)) = P1.at(static_cast<size_t>(i));
    r.P2.at(static_cast<size_t>(i)) = P2.at(static_cast<size_t>(i));
  }

  const std::array<double, 16> Q = {1, 0, 0, -r.cx,          0, 1, 0, -r.cy, 0, 0, 0,
                                    f, 0, 0, 1.0 / baseline, 0};
  for (int i = 0; i < 16; i++) {
    r.Q.at(static_cast<size_t>(i)) = Q.at(static_cast<size_t>(i));
  }
  return r;
}

enum class DistortionModel : std::uint8_t { RADTAN, FISHEYE };

inline void DistortRadtan(double x, double y, std::span<const double, 5> D, double& xd,
                          double& yd) {
  const double k1 = D[0];
  const double k2 = D[1];
  const double p1 = D[2];
  const double p2 = D[3];
  const double k3 = D[4];
  const double r2 = x * x + y * y;
  const double radial = 1 + k1 * r2 + k2 * r2 * r2 + k3 * r2 * r2 * r2;
  xd = x * radial + 2 * p1 * x * y + p2 * (r2 + 2 * x * x);
  yd = y * radial + p1 * (r2 + 2 * y * y) + 2 * p2 * x * y;
}

inline void DistortFisheye(double x, double y, std::span<const double, 9> K,
                           std::span<const double, 4> D, double& u, double& v) {
  const double r = std::sqrt(x * x + y * y);
  const double theta = std::atan(r);
  const double t2 = theta * theta;
  const double theta_d =
      theta * (1.0 + D[0] * t2 + D[1] * t2 * t2 + D[2] * t2 * t2 * t2 + D[3] * t2 * t2 * t2 * t2);
  const double scale = r > 1e-12 ? K[0] * theta_d / r : 0.0;
  u = K[2] + scale * x;
  v = K[5] + scale * y;
}

inline void Inv3(std::span<const double, 9> A, std::span<double, 9> out) {
  const double a = A[0];
  const double b = A[1];
  const double c = A[2];
  const double d = A[3];
  const double e = A[4];
  const double f = A[5];
  const double g = A[6];
  const double h = A[7];
  const double i = A[8];
  const double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
  if (!std::isfinite(det) || det == 0.0) {
    throw std::invalid_argument("the matrix to invert must be non-singular");
  }
  const double inv = 1.0 / det;
  out[0] = (e * i - f * h) * inv;
  out[1] = (c * h - b * i) * inv;
  out[2] = (b * f - c * e) * inv;
  out[3] = (f * g - d * i) * inv;
  out[4] = (a * i - c * g) * inv;
  out[5] = (c * d - a * f) * inv;
  out[6] = (d * h - e * g) * inv;
  out[7] = (b * g - a * h) * inv;
  out[8] = (a * e - b * d) * inv;
}

struct RectifyCalibration {
  std::span<const double, 9> K;
  std::span<const double, 5> D;
  std::span<const double, 9> R;
  std::span<const double, 12> P;
};

struct RectificationMaps {
  std::vector<float> x;
  std::vector<float> y;
};

inline void InitUndistortRectifyMap(const RectifyCalibration& calibration, StereoSize size,
                                    RectificationMaps& maps,
                                    DistortionModel model = DistortionModel::RADTAN) {
  const auto K = calibration.K;
  const auto D = calibration.D;
  const auto R = calibration.R;
  const auto P = calibration.P;
  const int width = size.width;
  const int height = size.height;
  auto& map_x = maps.x;
  auto& map_y = maps.y;
  duckdb::hyleon::media::RequireFiniteValues(std::span<const double>(K.data(), 9),
                                             "the camera intrinsics");
  duckdb::hyleon::media::RequireFiniteValues(std::span<const double>(D.data(), 5),
                                             "the distortion coefficients");
  duckdb::hyleon::media::RequireFiniteValues(std::span<const double>(R.data(), 9),
                                             "the rectification rotation");
  duckdb::hyleon::media::RequireFiniteValues(std::span<const double>(P.data(), 12),
                                             "the rectified projection");
  const auto pixel_count = static_cast<size_t>(width) * static_cast<size_t>(height);
  if (map_x.size() != pixel_count) {
    map_x.resize(pixel_count);
  }
  if (map_y.size() != pixel_count) {
    map_y.resize(pixel_count);
  }
  std::array<double, 9> Kp_inv{};
  Inv3(duckdb::hyleon::media::ProjectionBlock(P).values, Kp_inv);
  std::array<double, 9> Rinv{};
  const std::span<const double, 4> fisheye_d(D.data(), 4);
  duckdb::hyleon::media::Transpose3(R, Rinv);
  for (int v = 0; v < height; v++) {
    for (int u = 0; u < width; u++) {
      const double xr = Kp_inv[0] * u + Kp_inv[1] * v + Kp_inv[2];
      const double yr = Kp_inv[3] * u + Kp_inv[4] * v + Kp_inv[5];
      const double rx = Rinv[0] * xr + Rinv[1] * yr + Rinv[2];
      const double ry = Rinv[3] * xr + Rinv[4] * yr + Rinv[5];
      const double rz = Rinv[6] * xr + Rinv[7] * yr + Rinv[8];
      const double x = rx / rz;
      const double y = ry / rz;
      double us = 0.0;
      double vs = 0.0;
      if (model == DistortionModel::FISHEYE) {
        DistortFisheye(x, y, K, fisheye_d, us, vs);
      } else {
        double xd = 0.0;
        double yd = 0.0;
        DistortRadtan(x, y, D, xd, yd);
        us = K[0] * xd + K[1] * yd + K[2];
        vs = K[3] * xd + K[4] * yd + K[5];
      }
      const auto fx = static_cast<float>(us);
      const auto fy = static_cast<float>(vs);
      if (!std::isfinite(fx) || !std::isfinite(fy)) {
        throw std::invalid_argument("the undistort-rectify map must be finite");
      }
      map_x[v * width + u] = fx;
      map_y[v * width + u] = fy;
    }
  }
}

inline void Remap(const uint8_t* src, StereoSize src_size, const RectificationMaps& maps,
                  uint8_t* dst, StereoSize dst_size) {
  const int src_w = src_size.width;
  const int src_h = src_size.height;
  const int width = dst_size.width;
  const int height = dst_size.height;
  const auto& map_x = maps.x;
  const auto& map_y = maps.y;
  const std::span<const uint8_t> src_pixels(
      src, static_cast<size_t>(src_w) * static_cast<size_t>(src_h));
  const std::span<uint8_t> dst_pixels(dst,
                                      static_cast<size_t>(width) * static_cast<size_t>(height));
  for (int v = 0; v < height; v++) {
    for (int u = 0; u < width; u++) {
      const auto pixel =
          static_cast<size_t>(v) * static_cast<size_t>(width) + static_cast<size_t>(u);
      const float fx = map_x[v * width + u];
      const float fy = map_y[v * width + u];
      if (!std::isfinite(fx) || !std::isfinite(fy) || fx < 0 || fy < 0 ||
          fx >= static_cast<float>(src_w - 1) || fy >= static_cast<float>(src_h - 1)) {
        dst_pixels[pixel] = 0;
        continue;
      }
      const int x0 = static_cast<int>(fx);
      const int y0 = static_cast<int>(fy);
      const float dx = fx - static_cast<float>(x0);
      const float dy = fy - static_cast<float>(y0);
      const auto sample =
          static_cast<size_t>(y0) * static_cast<size_t>(src_w) + static_cast<size_t>(x0);
      const size_t next_row = sample + static_cast<size_t>(src_w);
      const float v00 = src_pixels[sample];
      const float v01 = src_pixels[sample + 1];
      const float v10 = src_pixels[next_row];
      const float v11 = src_pixels[next_row + 1];
      const float top = v00 + (v01 - v00) * dx;
      const float bot = v10 + (v11 - v10) * dx;
      dst_pixels[pixel] = static_cast<uint8_t>(top + (bot - top) * dy);
    }
  }
}

struct StereoPose {
  std::array<double, 9> R;
  std::array<double, 3> T;
};

inline void MulVec3(std::span<const double, 9> A, std::span<const double, 3> v,
                    std::span<double, 3> out) {
  for (int i = 0; i < 3; i++) {
    out[i] = A[i * 3 + 0] * v[0] + A[i * 3 + 1] * v[1] + A[i * 3 + 2] * v[2];
  }
}

inline void ProjectionToRigid(std::span<const double, 12> P, std::span<const double, 9> Kinv,
                              std::span<double, 9> R, std::span<double, 3> t) {
  for (int row = 0; row < 3; row++) {
    for (int col = 0; col < 3; col++) {
      R[row * 3 + col] = Kinv[row * 3 + 0] * P[0 * 4 + col] + Kinv[row * 3 + 1] * P[1 * 4 + col] +
                         Kinv[row * 3 + 2] * P[2 * 4 + col];
    }
    t[row] = Kinv[row * 3 + 0] * P[3] + Kinv[row * 3 + 1] * P[7] + Kinv[row * 3 + 2] * P[11];
  }
}

inline StereoPose RelativePoseFromProjection(std::span<const double, 12> P1,
                                             std::span<const double, 12> P2) {
  const std::array<double, 9> K1 = duckdb::hyleon::media::ProjectionBlock(P1).values;
  const std::array<double, 9> K2 = duckdb::hyleon::media::ProjectionBlock(P2).values;
  std::array<double, 9> K1inv{};
  std::array<double, 9> K2inv{};
  Inv3(K1, K1inv);
  Inv3(K2, K2inv);

  std::array<double, 9> R1{};
  std::array<double, 3> t1{};
  std::array<double, 9> R2{};
  std::array<double, 3> t2{};
  ProjectionToRigid(P1, K1inv, R1, t1);
  ProjectionToRigid(P2, K2inv, R2, t2);

  std::array<double, 9> R1t{};
  duckdb::hyleon::media::Transpose3(R1, R1t);

  StereoPose pose{};
  Mul33(R2, R1t, pose.R);
  std::array<double, 3> rotated{};
  MulVec3(pose.R, t1, rotated);
  for (int i = 0; i < 3; i++) {
    pose.T.at(static_cast<size_t>(i)) =
        t2.at(static_cast<size_t>(i)) - rotated.at(static_cast<size_t>(i));
  }
  return pose;
}

}
