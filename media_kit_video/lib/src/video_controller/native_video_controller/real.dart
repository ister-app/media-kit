/// This file is a part of media_kit (https://github.com/media-kit/media-kit).
///
/// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
/// All rights reserved.
/// Use of this source code is governed by MIT license that can be found in the LICENSE file.
import 'dart:io';
import 'dart:async';
import 'dart:convert';
import 'dart:collection';
import 'package:flutter/services.dart';
import 'package:flutter/foundation.dart';
import 'package:flutter/painting.dart';
import 'package:synchronized/synchronized.dart';

import 'package:media_kit/media_kit.dart';

import 'package:media_kit_video/src/utils/query_decoders.dart';
import 'package:media_kit_video/src/video_controller/output_size.dart';
import 'package:media_kit_video/src/video_controller/platform_video_controller.dart';

/// {@template native_video_controller}
///
/// NativeVideoController
/// ---------------------
///
/// The [PlatformVideoController] implementation based on native C/C++ used on:
/// * Windows
/// * GNU/Linux
/// * macOS
/// * iOS
///
/// {@endtemplate}
class NativeVideoController extends PlatformVideoController {
  /// Whether [NativeVideoController] is supported on the current platform or not.
  static bool get supported =>
      Platform.isWindows ||
      Platform.isLinux ||
      Platform.isMacOS ||
      Platform.isIOS;

  /// Fixed width of the video output.
  int? width;

  /// Fixed height of the video output.
  int? height;

  /// Width of the video (from [VideoParams]).
  int? videoParamsWidth;

  /// Height of the video (from [VideoParams]).
  int? videoParamsHeight;

  /// The size last handed to the native video output, so the same one is not
  /// pushed twice.
  int? _pushedWidth;
  int? _pushedHeight;

  /// The [Video] widgets showing this output, with their box in physical
  /// pixels and their [BoxFit]. See [setViewport].
  final _viewports = <Object, (Size, BoxFit)>{};

  /// Collapses the stream of sizes a window resize produces into one push.
  Timer? _viewportDebounce;

  /// [Lock] used to synchronize [onLoadHooks], [onUnloadHooks] & [subscription].
  final lock = Lock();

  NativePlayer get platform => player.platform as NativePlayer;

  Future<void> setProperty(String key, String value) async {
    await platform.setProperty(key, value, waitForInitialization: false);
  }

  Future<void> setProperties(Map<String, String> properties) async {
    // ORDER IS IMPORTANT.
    for (final entry in properties.entries) {
      await setProperty(entry.key, entry.value);
    }
  }

  /// [StreamSubscription] for listening to video [Rect].
  StreamSubscription<VideoParams>? videoParamsSubscription;

  /// {@macro native_video_controller}
  NativeVideoController._(
    super.player,
    super.configuration,
  )   : width = configuration.width,
        height = configuration.height {
    videoParamsSubscription = player.stream.videoParams.listen(
      (event) => _refreshVideoOutputSize(fallback: event),
    );
  }

  /// Pushes the video output's size to the native side.
  ///
  /// The size is read from `video-out-params` — the output size *after*
  /// filters, rotation metadata and any `video-crop` — not from
  /// `video-params` ([fallback], the decoded size), which knows nothing about
  /// cropping: sizing the texture from it letterboxes a cropped video back
  /// into the uncropped aspect. `video-out-params` is also observed (see
  /// [_observeVideoOutParams]) because a `video-crop` set after the load emits
  /// no [VideoParams] event.
  Future<void> _refreshVideoOutputSize({VideoParams? fallback}) =>
      lock.synchronized(() async {
        final (outParams, mayFallBack) = await _readVideoOutParams();
        if (outParams == null && !mayFallBack) return;
        int? dw, dh, rotate;
        if (outParams != null) {
          (dw, dh, rotate) = outParams;
        } else {
          fallback ??= player.state.videoParams;
          dw = fallback?.dw;
          dh = fallback?.dh;
          rotate = fallback?.rotate ?? 0;
        }
        if ([0, null].contains(dw) || [0, null].contains(dh)) {
          return;
        }

        final int width;
        final int height;
        if (rotate == 0 || rotate == 180) {
          width = dw!;
          height = dh!;
        } else {
          // width & height are swapped for 90 or 270 degrees rotation.
          width = dh!;
          height = dw!;
        }

        videoParamsWidth = width;
        videoParamsHeight = height;

        await _pushOutputSize();
      });

  /// The size the native output should have for the current video: the
  /// video's own, or — with [VideoControllerConfiguration.fitOutputToWidget]
  /// — the size the largest [Video] widget shows it at.
  (int, int)? _targetOutputSize() {
    final videoWidth = videoParamsWidth;
    final videoHeight = videoParamsHeight;
    if (videoWidth == null || videoHeight == null) return null;
    if (!configuration.fitOutputToWidget || _viewports.isEmpty) {
      return (videoWidth, videoHeight);
    }
    // Several widgets can show one output (the embedded view and its
    // fullscreen copy): render for the largest, the others scale down.
    final (size, fit) = _viewports.values.reduce(
      (a, b) => a.$1.width * a.$1.height >= b.$1.width * b.$1.height ? a : b,
    );
    return fittedOutputSize(
      videoWidth: videoWidth,
      videoHeight: videoHeight,
      viewportWidth: size.width,
      viewportHeight: size.height,
      fit: fit,
    );
  }

  /// Hands [_targetOutputSize] to the native side when it changed. Must run
  /// inside [lock]. A fixed size from [setSize] stays in charge.
  Future<void> _pushOutputSize() async {
    if (width != null && height != null) return;
    final target = _targetOutputSize();
    if (target == null) return;
    final (targetWidth, targetHeight) = target;
    if (_pushedWidth == targetWidth && _pushedHeight == targetHeight) return;
    _pushedWidth = targetWidth;
    _pushedHeight = targetHeight;
    final int handle = await player.handle;
    await _channel.invokeMethod(
      'VideoOutputManager.SetSize',
      {
        'handle': handle.toString(),
        'width': targetWidth.toString(),
        'height': targetHeight.toString(),
      },
    );
  }

  @override
  void setViewport(Object owner, Size? size, {BoxFit fit = BoxFit.contain}) {
    if (!configuration.fitOutputToWidget) return;
    if (size == null) {
      if (_viewports.remove(owner) == null) return;
    } else {
      if (_viewports[owner] == (size, fit)) return;
      _viewports[owner] = (size, fit);
    }
    // Dragging a window edge reports a new size every frame; each one would
    // rebuild the output's buffers. Wait for the size to settle.
    _viewportDebounce?.cancel();
    _viewportDebounce = Timer(
      const Duration(milliseconds: 150),
      () => lock.synchronized(_pushOutputSize),
    );
  }

  /// Reads `dw`/`dh`/`rotate` from `video-out-params` in a *single* property
  /// fetch, which mpv answers with the whole node as JSON.
  ///
  /// Fetching `video-out-params/dw` and `/dh` separately can tear: mpv may
  /// update between the two reads, which yields a size that never existed
  /// (a 960x1080 surface for a 960x540 video). Every such bogus size triggers
  /// a surface resize, which re-initializes the video output, which produces
  /// new parameters — an endless resize loop that never renders a frame.
  /// The output size to give the video output, or null to leave it alone.
  ///
  /// Returns `(null, true)` while the size is simply not known yet, so the
  /// caller can fall back to [VideoParams]; `(null, false)` when the video
  /// output is busy showing something that is not our video.
  Future<((int, int, int)?, bool)> _readVideoOutParams() async {
    try {
      final decoded = await _readParams('video-params');
      // Nothing is decoding: all mpv can report is the --force-window
      // placeholder, so there is no size worth pushing.
      if (decoded == null) return (null, false);
      final out = await _readParams('video-out-params');
      if (out == null) return (null, true);
      // The video output also renders mpv's --force-window placeholder (a
      // 960x540 rgba frame) whenever nothing is on screen — including the
      // moment our own resize re-initializes --vo — and reports *that* through
      // `video-out-params`. It describes our video only when the coded
      // dimensions match; a crop changes dw/dh, never w/h. Falling back to
      // [VideoParams] here would push the *uncropped* size and bounce the
      // surface between the two forever.
      if (out['w'] != decoded['w'] || out['h'] != decoded['h']) {
        return (null, false);
      }
      int asInt(Object? v) => v is num ? v.toInt() : 0;
      return ((asInt(out['dw']), asInt(out['dh']), asInt(out['rotate'])), false);
    } catch (_) {
      return (null, true);
    }
  }

  /// Reads one of mpv's `*-params` node properties, which it answers as JSON.
  /// Null when the property is empty, which is what it reports while nothing
  /// is decoding.
  Future<Map?> _readParams(String property) async {
    final raw = await platform.getProperty(
      property,
      waitForInitialization: false,
    );
    if (raw.isEmpty) return null;
    final map = json.decode(raw);
    return map is Map && map['w'] is num && (map['w'] as num) > 0 ? map : null;
  }

  /// Property observed for output-size changes that emit no [VideoParams]
  /// event (e.g. setting `video-crop` during playback).
  static const _observedOutParams = ['video-out-params'];

  Future<void> _observeVideoOutParams() async {
    for (final property in _observedOutParams) {
      await platform.observeProperty(
        property,
        (_) => _refreshVideoOutputSize(),
        // This runs during VideoController creation; waiting on the video
        // controller's own initialization would deadlock.
        waitForInitialization: false,
      );
    }
  }

  /// {@macro native_video_controller}
  static Future<PlatformVideoController> create(
    Player player,
    VideoControllerConfiguration configuration,
  ) async {
    // Update [configuration] to have default values.
    configuration = configuration.copyWith(
      vo: configuration.vo ?? 'libmpv',
      hwdec: configuration.hwdec ?? 'auto',
    );

    // Retrieve the native handle of the [Player].
    final handle = await player.handle;
    // Return the existing [VideoController] if it's already created.
    if (_controllers.containsKey(handle)) {
      return _controllers[handle]!;
    }

    // In case no video-decoders are found, this means media_kit_libs_***_audio is being used.
    // Thus, --vid=no is required to prevent libmpv from trying to decode video (otherwise bad things may happen).
    //
    // Search for common H264 decoder to check if video support is available.
    final decoders = await queryDecoders(handle);
    if (!decoders.contains('h264')) {
      throw UnsupportedError(
        '[VideoController] is not available.'
        ' '
        'Please use media_kit_libs_***_video instead of media_kit_libs_***_audio.',
      );
    }

    // Creation:
    final controller = NativeVideoController._(
      player,
      configuration,
    );

    // Register [_dispose] for execution upon [Player.dispose].
    player.platform?.release.add(controller._dispose);

    // Store the [NativeVideoController] in the [_controllers].
    _controllers[handle] = controller;

    await controller.setProperties(
      {
        'vo': configuration.vo!,
        'hwdec': configuration.hwdec!,
        'vid': 'auto',
      },
    );

    await controller._observeVideoOutParams();

    // Wait until first texture ID is received.
    // We are not waiting on the native-side itself because it will block the UI thread.
    final completer = Completer<void>();
    void listener() {
      final value = controller.id.value;
      if (value != null) {
        debugPrint('NativeVideoController: Texture ID: $value');
        completer.complete();
      }
    }

    controller.id.addListener(listener);

    await _channel.invokeMethod(
      'VideoOutputManager.Create',
      {
        'handle': handle.toString(),
        'configuration': {
          'width': configuration.width.toString(),
          'height': configuration.height.toString(),
          'enableHardwareAcceleration':
              configuration.enableHardwareAcceleration,
        },
      },
    );

    await completer.future;
    controller.id.removeListener(listener);

    // Return the [VideoController].
    return controller;
  }

  /// Sets the required size of the video output.
  /// This may yield substantial performance improvements if a small [width] & [height] is specified.
  ///
  /// Remember:
  /// * “Premature optimization is the root of all evil”
  /// * “With great power comes great responsibility”
  @override
  Future<void> setSize({
    int? width,
    int? height,
  }) async {
    final handle = await player.handle;
    if (this.width == width && this.height == height) {
      // No need to resize if the requested size is same as the current size.
      return;
    }
    if (width != null && height != null) {
      this.width = width;
      this.height = height;
      _pushedWidth = width;
      _pushedHeight = height;
      await _channel.invokeMethod(
        'VideoOutputManager.SetSize',
        {
          'handle': handle.toString(),
          'width': width.toString(),
          'height': height.toString(),
        },
      );
    } else {
      this.width = null;
      this.height = null;
      _pushedWidth = null;
      _pushedHeight = null;
      if (_targetOutputSize() != null) {
        await lock.synchronized(_pushOutputSize);
      } else {
        await _channel.invokeMethod(
          'VideoOutputManager.SetSize',
          {
            'handle': handle.toString(),
            'width': 'null',
            'height': 'null',
          },
        );
      }
    }
  }

  /// Disposes the instance. Releases allocated resources back to the system.
  Future<void> _dispose() async {
    super.dispose();
    _viewportDebounce?.cancel();
    await videoParamsSubscription?.cancel();
    for (final property in _observedOutParams) {
      try {
        await platform.unobserveProperty(property,
            waitForInitialization: false);
      } catch (_) {
        // Player may already be disposed; unobserving is best-effort.
      }
    }
    final handle = await player.handle;
    _controllers.remove(handle);
    await _channel.invokeMethod(
      'VideoOutputManager.Dispose',
      {
        'handle': handle.toString(),
      },
    );
  }

  /// Currently created [NativeVideoController]s.
  /// This is used to notify about updated texture IDs & [Rect]s through [_channel].
  static final _controllers = HashMap<int, NativeVideoController>();

  /// [MethodChannel] for invoking platform specific native implementation.
  static final _channel =
      const MethodChannel('com.alexmercerind/media_kit_video')
        ..setMethodCallHandler(
          (MethodCall call) async {
            try {
              debugPrint(call.method.toString());
              debugPrint(call.arguments.toString());
              switch (call.method) {
                case 'VideoOutput.Resize':
                  {
                    // Notify about updated texture ID & [Rect].
                    final int handle = call.arguments['handle'];
                    final Rect rect = Rect.fromLTWH(
                      call.arguments['rect']['left'] * 1.0,
                      call.arguments['rect']['top'] * 1.0,
                      call.arguments['rect']['width'] * 1.0,
                      call.arguments['rect']['height'] * 1.0,
                    );
                    final int id = call.arguments['id'];
                    _controllers[handle]?.rect.value = rect;
                    _controllers[handle]?.id.value = id;
                    // Notify about the first frame being rendered.
                    if (rect.width > 0 && rect.height > 0) {
                      final completer = _controllers[handle]
                          ?.waitUntilFirstFrameRenderedCompleter;
                      if (!(completer?.isCompleted ?? true)) {
                        completer?.complete();
                      }
                    }
                    break;
                  }
                default:
                  {
                    break;
                  }
              }
            } catch (exception, stacktrace) {
              debugPrint(exception.toString());
              debugPrint(stacktrace.toString());
            }
          },
        );
}
