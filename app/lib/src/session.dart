import 'dart:async';
import 'dart:convert';
import 'dart:io';

import 'package:crypto/crypto.dart';
import 'package:flutter/foundation.dart';
import 'package:flutter/services.dart';
import 'package:path/path.dart' as p;
import 'package:xterm/xterm.dart';

import 'game_library.dart';
import 'gog/gog_http.dart';
import 'gog/gog_library.dart';
import 'gog/install_script_registry.dart';
import 'steam/install_script.dart';

class GuestWindow {
  GuestWindow({
    required this.handle,
    required this.textureId,
    required this.width,
    required this.height,
    required this.title,
    required this.visible,
  });

  final int handle;
  final int textureId;
  int width;
  int height;
  String title;
  bool visible;
}

enum MouseButton { left, right, middle }

class SessionStats {
  const SessionStats({
    required this.framesPerSecond,
    required this.worstPresentInterval,
    required this.residentBytes,
    this.thermalStatus,
  });

  final double framesPerSecond;

  /// The longest time between two presented frames since the previous report; not the GPU's render time.
  final Duration worstPresentInterval;

  final int residentBytes;

  /// Android's PowerManager.THERMAL_STATUS_*, null where the device does not report it.
  final int? thermalStatus;
}

/// Where the guest put the cursor itself, in client coordinates of [window].
class GuestCursor {
  const GuestCursor(this.window, this.x, this.y);

  final int window;
  final int x;
  final int y;
}

class OutputLine {
  const OutputLine(this.text, this.color);

  final String text;

  /// The emulator's logger color index, or -1 for the guest's own stdout.
  final int color;
}

enum SessionState { idle, starting, running, exited }

/// One emulated game, running in the launcher's `:sogen` service process.
class GameSession extends ChangeNotifier {
  GameSession() {
    _subscription = _events.receiveBroadcastStream().listen((event) => _handle(event as Map<Object?, Object?>));
    terminal
      ..onOutput = consoleInput
      ..onResize = (columns, rows, _, _) => _methods.invokeMethod('consoleResize', {'columns': columns, 'rows': rows});
  }

  static const _methods = MethodChannel('dev.sogen.app/session');
  static const _events = EventChannel('dev.sogen.app/session/events');
  static const _maxOutputLines = 2000;
  static const _maxTerminalLines = 10000;
  static const _stdoutColor = -1;
  // The emulator logger's red, which the output view shows as an error.
  static const _errorColor = 1;

  late final StreamSubscription<dynamic> _subscription;
  final Map<int, GuestWindow> _windows = {};
  final List<OutputLine> _output = [];
  late final ByteConversionSink _console = const Utf8Decoder(allowMalformed: true)
      .startChunkedConversion(_ConsoleSink(this));
  bool _stopRequested = false;
  bool _disposed = false;

  SessionState state = SessionState.idle;

  /// Null when the emulator process died without reporting an exit code.
  int? exitCode;

  /// Why the game could not be started, if it never ran.
  String? error;

  String? savedTo;

  String? saveError;

  /// When the game started running, or null if it never did.
  DateTime? startedAt;

  List<GuestWindow> get windows => _windows.values.toList(growable: false);

  /// Windows whose cursor the guest confined and hid, so that input moves the mouse by deltas, as for mouse-look.
  final Set<int> relativeMouseWindows = {};

  /// The window that is shown and receives input: the most recently created visible top-level window.
  GuestWindow? get primaryWindow => _windows.values.where((window) => window.visible).lastOrNull;

  List<OutputLine> get output => List.unmodifiable(_output);

  /// What the guest and its child processes write to their console, and where the user types into it.
  final Terminal terminal = Terminal(maxLines: _maxTerminalLines);

  /// Updated separately from the other session state, since games may move the cursor every frame.
  final ValueNotifier<GuestCursor?> guestCursor = ValueNotifier(null);

  /// The latest cursor position, whether the guest moved the cursor or the player did.
  GuestCursor? get pointer => _pointer;
  GuestCursor? _pointer;

  /// Reported while [setStatsInterval] is above zero.
  final ValueNotifier<SessionStats?> stats = ValueNotifier(null);
  int? _reportedFrames;
  final Stopwatch _sinceReport = Stopwatch();

  /// Returns false if another game is still running. Any other failure ends the session with [error] set.
  Future<bool> start(
    Game game, {
    required String emulationRoot,
    int steamId = 0,
    Uint8List? steamOwnershipTicket,
    String? resumeFile,
  }) async {
    _windows.clear();
    _output.clear();
    exitCode = null;
    error = null;
    savedTo = null;
    saveError = null;
    startedAt = null;
    state = SessionState.starting;

    if (_stopRequested) {
      return true;
    }

    if (!game.hasFolderAccess) {
      return _failStart('Sogen cannot read this game folder anymore. Edit the game and choose its folder again.');
    }

    final installId = installIdOf(game.directory);
    final installed = installId == null ? null : Directory(p.join((await installedGamesDirectory()).path, installId));
    // Backups leave installed games out, so a restored library can list games whose files are gone.
    if (installed != null && !installed.existsSync()) {
      return _failStart('The files of this game are missing. Remove the game and install it again.');
    }

    final layers = await layerDirectory(game);
    final mount = {guestGameDirectory: installed?.path ?? game.directory};
    final installScriptRegistryFiles = [if (installed != null) ?await _writeInstallScriptRegistry(game, installed)];
    final started =
        await _methods.invokeMethod<bool>('start', {
          'emulationRoot': emulationRoot,
          'application': game.guestExecutable,
          'arguments': game.arguments,
          // The Steam client starts its games with these, and steam_api.dll relaunches a game through Steam without them.
          'environment': {
            ...game.environment,
            if (game.steamAppId != 0) ...{'SteamAppId': '${game.steamAppId}', 'SteamGameId': '${game.steamAppId}'},
          },
          if (installId == null) 'documentMounts': mount else 'directoryMounts': mount,
          'layerDirectory': layers.path,
          'rootLayerDirectory': (await rootLayerDirectory(game)).path,
          'workingDirectory': game.guestWorkingDirectory,
          'backend': 'fex',
          'liveNetwork': game.liveNetwork,
          'maxDisplayMode': game.maxDisplayMode?.name ?? '',
          'steamAppId': game.steamAppId,
          'steamId': game.steamAppId != 0 ? steamId : 0,
          'steamLanguage': game.steamAppId != 0 ? game.source!.language : '',
          'steamOwnershipTicket': steamOwnershipTicket ?? Uint8List(0),
          'steamOwnershipTicketDigest': steamOwnershipTicket == null
              ? ''
              : sha256.convert(steamOwnershipTicket).toString(),
          'resumeFile': resumeFile ?? '',
          'expandedRegistryFiles': installScriptRegistryFiles,
          'registryState': (await registryStateFile(game)).path,
        }) ??
        false;

    if (_disposed) {
      return started;
    }

    state = started ? SessionState.running : SessionState.idle;
    if (started) {
      startedAt = DateTime.now();
    }
    notifyListeners();
    return started;
  }

  /// Writes the registry values the game's install script sets, as its store does when it installs the game. Later
  /// sessions start from the registry state the game saved, so its own changes to these values are kept.
  Future<String?> _writeInstallScriptRegistry(Game game, Directory installed) async {
    if ((await registryStateFile(game)).existsSync()) {
      return null;
    }

    final String? registry;
    try {
      registry = await _readInstallScriptRegistry(game, installed);
    } on FormatException {
      return null;
    } on GogException {
      return null;
    }
    if (registry == null) {
      return null;
    }

    final file = await startupRegistryFile(game);
    await file.parent.create(recursive: true);
    await file.writeAsString(registry);
    return file.path;
  }

  Future<String?> _readInstallScriptRegistry(Game game, Directory installed) async {
    final source = game.source;
    if (source != null && source.store == GogLibrary.store) {
      final script = File(p.join(installed.path, 'goggame-${source.productId}.script'));
      return script.existsSync()
          ? gogInstallScriptRegistry(
              await script.readAsBytes(),
              language: source.language,
              productId: source.productId,
              guestInstallDirectory: guestGameDirectory,
            )
          : null;
    }

    final script = File(p.join(installed.path, 'installscript.vdf'));
    return script.existsSync()
        ? installScriptRegistry(
            await script.readAsString(),
            guestGameDirectory,
            language: source?.language ?? 'english',
          )
        : null;
  }

  Future<void> stop() {
    _stopRequested = true;
    return _methods.invokeMethod('stop');
  }

  /// Saves the game to [destination] and ends the session; a failure leaves it running and sets [saveError].
  Future<void> suspend(String destination) {
    saveError = null;
    return _methods.invokeMethod('suspend', {'destination': destination});
  }

  void consoleInput(String data) => _methods.invokeMethod('consoleInput', {'data': utf8.encode(data)});

  Future<void> setInputWindow(GuestWindow? window) =>
      _methods.invokeMethod('setInputWindow', {'window': window?.handle ?? 0});

  void mouseMove(GuestWindow window, int x, int y) {
    _pointer = GuestCursor(window.handle, x, y);
    _methods.invokeMethod('mouseMove', {'window': window.handle, 'x': x, 'y': y});
  }

  void mouseMotion(GuestWindow window, int dx, int dy) =>
      _methods.invokeMethod('mouseMotion', {'window': window.handle, 'dx': dx, 'dy': dy});

  void mouseButton(GuestWindow window, MouseButton button, {required bool down, required int x, required int y}) {
    _pointer = GuestCursor(window.handle, x, y);
    _methods.invokeMethod('mouseButton', {
      'window': window.handle,
      'button': button.index,
      'down': down,
      'x': x,
      'y': y,
    });
  }

  void mouseWheel(GuestWindow window, int delta, int x, int y) =>
      _methods.invokeMethod('mouseWheel', {'window': window.handle, 'delta': delta, 'x': x, 'y': y});

  void key(GuestWindow window, int androidKeyCode, {required bool down}) =>
      _methods.invokeMethod('key', {'window': window.handle, 'keyCode': androidKeyCode, 'down': down});

  void text(GuestWindow window, String text) => _methods.invokeMethod('text', {'window': window.handle, 'text': text});

  void close(GuestWindow window) => _methods.invokeMethod('close', {'window': window.handle});

  void _handle(Map<Object?, Object?> event) {
    final window = (event['window'] as num?)?.toInt();

    if (event['event'] == 'stats') {
      _onStats(event);
      return;
    }

    if (event['event'] == 'cursorMoved') {
      _pointer = guestCursor.value = GuestCursor(window!, event['x'] as int, event['y'] as int);
      return;
    }

    switch (event['event']) {
      case 'output':
        _addOutput(event['text'] as String, (event['color'] as num).toInt());
      case 'console':
        _console.add(event['data'] as Uint8List);
      case 'windowCreated':
        _windows[window!] = GuestWindow(
          handle: window,
          textureId: (event['texture'] as num).toInt(),
          width: event['width'] as int,
          height: event['height'] as int,
          title: event['title'] as String,
          visible: event['visible'] as bool,
        );
      case 'windowDestroyed':
        _windows.remove(window);
        relativeMouseWindows.remove(window);
      case 'relativeMouse':
        if (event['relative'] as bool) {
          relativeMouseWindows.add(window!);
        } else {
          relativeMouseWindows.remove(window);
        }
      case 'windowResized':
        _windows[window]
          ?..width = event['width'] as int
          ..height = event['height'] as int;
      case 'windowVisibility':
        _windows[window]?.visible = event['visible'] as bool;
      case 'windowTitle':
        _windows[window]?.title = event['title'] as String;
      case 'snapshot':
        final saveFailure = event['error'] as String;
        if (saveFailure.isEmpty) {
          savedTo = event['path'] as String;
        } else {
          saveError = saveFailure;
        }
      case 'exit':
        _windows.clear();
        relativeMouseWindows.clear();
        exitCode = event['exitCode'] as int?;
        state = SessionState.exited;
        terminal.write(exitCode == null ? '\r\n[Crashed]\r\n' : '\r\n[Exited with code $exitCode]\r\n');
    }

    notifyListeners();
  }

  bool _failStart(String message) {
    error = message;
    _addOutput(message, _errorColor);
    state = SessionState.exited;
    notifyListeners();
    return true;
  }

  void _addOutput(String text, int color) {
    _output.addAll(text.trimRight().split('\n').map((line) => OutputLine(line, color)));
    if (_output.length > _maxOutputLines) {
      _output.removeRange(0, _output.length - _maxOutputLines);
    }
  }

  void _addConsoleText(String text) {
    terminal.write(text);
    _addOutput(text, _stdoutColor);
  }

  void setFrameLimit(int framesPerSecond) =>
      _methods.invokeMethod('setFrameLimit', {'framesPerSecond': framesPerSecond});

  void setStatsInterval(Duration interval) {
    _reportedFrames = null;
    stats.value = null;
    _methods.invokeMethod('setStatsInterval', {'milliseconds': interval.inMilliseconds});
  }

  void _onStats(Map<Object?, Object?> event) {
    final frames = (event['frames'] as num).toInt();
    final previousFrames = _reportedFrames;
    final elapsed = _sinceReport.elapsedMicroseconds;
    _reportedFrames = frames;
    _sinceReport
      ..reset()
      ..start();
    if (previousFrames == null) {
      return;
    }

    stats.value = SessionStats(
      framesPerSecond: elapsed > 0 ? (frames - previousFrames) * Duration.microsecondsPerSecond / elapsed : 0,
      worstPresentInterval: Duration(microseconds: (event['worstPresentIntervalNs'] as num).toInt() ~/ 1000),
      residentBytes: (event['residentBytes'] as num).toInt(),
      thermalStatus: (event['thermalStatus'] as num?)?.toInt(),
    );
  }

  @override
  void dispose() {
    _disposed = true;
    _subscription.cancel();
    _console.close();
    guestCursor.dispose();
    stats.dispose();
    super.dispose();
  }
}

class _ConsoleSink implements Sink<String> {
  _ConsoleSink(this._session);

  final GameSession _session;

  @override
  void add(String data) => _session._addConsoleText(data);

  @override
  void close() {}
}
