import 'package:flutter/painting.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:media_kit_video/src/video_controller/output_size.dart';

void main() {
  (int, int) fit(int vw, int vh, double w, double h,
          [BoxFit fit = BoxFit.contain]) =>
      fittedOutputSize(
        videoWidth: vw,
        videoHeight: vh,
        viewportWidth: w,
        viewportHeight: h,
        fit: fit,
      );

  test('a larger video is rendered at the viewport size', () {
    expect(fit(3840, 2160, 1280, 720), (1280, 720));
  });

  test('a smaller video is rendered up to the viewport size', () {
    expect(fit(1280, 720, 3840, 2160), (3840, 2160));
  });

  test('contain keeps the aspect ratio inside a wider viewport', () {
    // A 4:3 video in a 16:9 box is pillarboxed: full height, narrower.
    expect(fit(1440, 1080, 1920, 1080), (1440, 1080));
    expect(fit(1440, 1080, 1280, 720), (960, 720));
  });

  test('contain keeps the aspect ratio inside a taller viewport', () {
    // A 2.39:1 crop in a 16:9 box is letterboxed.
    expect(fit(1920, 804, 1280, 720), (1280, 536));
  });

  test('cover renders large enough to fill the viewport', () {
    expect(fit(1920, 804, 1280, 720, BoxFit.cover), (1719, 720));
  });

  test('nothing to fit to leaves the video size', () {
    expect(fit(1920, 1080, 0, 0), (1920, 1080));
    expect(fit(1920, 1080, double.infinity, 720), (1920, 1080));
  });

  test('an unknown video size is passed through', () {
    expect(fit(0, 0, 1280, 720), (0, 0));
  });

  test('the output never exceeds the largest allowed side', () {
    final (w, h) = fit(1920, 1080, 30000, 30000, BoxFit.cover);
    expect(w, lessThanOrEqualTo(kMaxFittedOutputSide));
    expect(h, lessThanOrEqualTo(kMaxFittedOutputSide));
    expect(w / h, closeTo(16 / 9, 0.01));
  });
}
