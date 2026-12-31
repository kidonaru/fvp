import 'dart:async';
import 'dart:ffi';
import 'dart:io';
import 'dart:typed_data';

import 'package:flutter/foundation.dart' show debugPrint;
import 'package:flutter_test/flutter_test.dart';
import 'package:fvp/mdk.dart';
import 'package:fvp/src/flac_attached_picture.dart';
import 'package:fvp/src/lib.dart';
import 'package:fvp/src/video_player_mdk.dart';

void main() {
  if (!Platform.isWindows) return;
  setUp(() {
    final library = Libfvp.instance;
    library.lookupFunction<Void Function(), void Function()>(
        'MdkCallbacksStartup')();
    addTearDown(library.lookupFunction<Void Function(), void Function()>(
        'MdkCallbacksShutdown'));
  });

  test('排他出力の一時停止中はシーク先の時刻をミリ秒で返す', () async {
    final player = Player();
    addTearDown(player.disposeAsync);
    expect(player.enableWasapiExclusive(), isTrue);
    player.media = File('../../sample/sample.flac').absolute.path;
    expect(await player.prepare(), greaterThanOrEqualTo(0));
    disableFlacAttachedPictureTracks(
      player.mediaInfo,
      () => player.setActiveTracks(MediaType.video, const []),
    );
    player.volume = 0.5;
    player.mute = true;
    player.state = PlaybackState.paused;
    final result = await player.seek(
        position: 1234, flags: const SeekFlag(SeekFlag.fromStart));
    expect(result, greaterThanOrEqualTo(0));
    expect(player.position, 1234);

    // 終端後の再 prepare 相当で現在位置より前へ prepare したとき、
    // WASAPI 排他シンクの時計も巻き戻り一時停止保持されること
    expect(
      await player.prepare(
        position: 500,
        flags: const SeekFlag(SeekFlag.fromStart),
      ),
      greaterThanOrEqualTo(0),
    );
    expect(player.position, 500);
    await Future<void>.delayed(const Duration(milliseconds: 100));
    expect(player.position, 500);
  });

  test('12345 Hz の排他出力失敗を Dart に通知する', () async {
    final directory = Directory.systemTemp.createTempSync('wasapi-');
    addTearDown(() => directory.deleteSync(recursive: true));
    final wav = File('${directory.path}/test.wav');
    const rate = 12345;
    const size = rate * 4 * 3;
    final data = ByteData(44 + size);
    final bytes = data.buffer.asUint8List();
    bytes.setRange(0, 4, 'RIFF'.codeUnits);
    bytes.setRange(8, 16, 'WAVEfmt '.codeUnits);
    bytes.setRange(36, 40, 'data'.codeUnits);
    data
      ..setUint32(4, 36 + size, Endian.little)
      ..setUint32(16, 16, Endian.little)
      ..setUint16(20, 1, Endian.little)
      ..setUint16(22, 2, Endian.little)
      ..setUint32(24, rate, Endian.little)
      ..setUint32(28, rate * 4, Endian.little)
      ..setUint16(32, 4, Endian.little)
      ..setUint16(34, 16, Endian.little)
      ..setUint32(40, size, Endian.little);
    wav.writeAsBytesSync(bytes);
    final failure = Completer<(int, String)>();
    final player = MdkVideoPlayer(onWasapiFailure: (error, detail) {
      failure.complete((error, detail));
    });
    addTearDown(player.disposeAsync);
    expect(player.enableWasapiExclusive(), isTrue);
    player.media = wav.path;
    expect(await player.prepare(), greaterThanOrEqualTo(0));
    player.state = PlaybackState.playing;
    final (error, detail) =
        await failure.future.timeout(const Duration(seconds: 5));
    debugPrint('排他出力の失敗通知 0x${error.toUnsigned(32).toRadixString(16)} $detail');
    expect(error.toUnsigned(32), 0x88890008);
    expect(detail, isNotEmpty);
  });
}
