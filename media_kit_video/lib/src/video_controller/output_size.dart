/// This file is a part of media_kit (https://github.com/media-kit/media-kit).
///
/// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
/// All rights reserved.
/// Use of this source code is governed by MIT license that can be found in the LICENSE file.
import 'dart:math' as math;

import 'package:flutter/painting.dart';

/// Largest side handed to the video output: well inside what any GPU the
/// desktop builds run on accepts for a texture, and far beyond any screen.
const int kMaxFittedOutputSide = 8192;

/// The size, in physical pixels, the video output should render at so that a
/// [videoWidth]x[videoHeight] video shown with [fit] in a viewport of
/// [viewportWidth]x[viewportHeight] physical pixels needs no further scaling
/// by Flutter.
///
/// The result keeps the video's aspect ratio: the widget still lays the
/// texture out with the same [fit], it merely finds it at (very nearly) its
/// final size. Leaving the scaling to mpv is the point — its scalers are a
/// good deal better than the bilinear tap a texture gets, and a video larger
/// than its widget is no longer rendered at full size only to be shrunk.
///
/// Returns the video's own size when there is nothing sensible to fit to.
(int, int) fittedOutputSize({
  required int videoWidth,
  required int videoHeight,
  required double viewportWidth,
  required double viewportHeight,
  BoxFit fit = BoxFit.contain,
}) {
  if (videoWidth <= 0 || videoHeight <= 0) return (videoWidth, videoHeight);
  if (!viewportWidth.isFinite ||
      !viewportHeight.isFinite ||
      viewportWidth < 1 ||
      viewportHeight < 1) {
    return (videoWidth, videoHeight);
  }
  final sx = viewportWidth / videoWidth;
  final sy = viewportHeight / videoHeight;
  double scale;
  switch (fit) {
    case BoxFit.cover:
      scale = math.max(sx, sy);
    case BoxFit.fitWidth:
      scale = sx;
    case BoxFit.fitHeight:
      scale = sy;
    case BoxFit.none:
      scale = 1.0;
    case BoxFit.scaleDown:
      scale = math.min(1.0, math.min(sx, sy));
    case BoxFit.contain:
    case BoxFit.fill:
      // `fill` distorts; render at the contained size and let the widget
      // stretch it, rather than bake the distortion into the output.
      scale = math.min(sx, sy);
  }
  final longest = math.max(videoWidth, videoHeight) * scale;
  if (longest > kMaxFittedOutputSide) {
    scale *= kMaxFittedOutputSide / longest;
  }
  final width = math.max(2, (videoWidth * scale).round());
  final height = math.max(2, (videoHeight * scale).round());
  return (width, height);
}
