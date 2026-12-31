# fvp fork notes

- ベース: upstream master `b45f3e9411306c1e855813fc4a8718c1758ece3d` (`v0.41.0`)
- 対象リリース: pub.dev `fvp 0.41.0`
- fork: https://github.com/kidonaru/fvp
- 参照方法: 親リポジトリの `app/pubspec.yaml` から `dependency_overrides.fvp.path: ../third_party/fvp`

## 上流に取り込まれた旧パッチ（v0.41.0 更新時に撤去）

- `dispose` 後イベントの未捕捉例外対策（`disposable_event_controller.dart`）: 上流 `v0.39.1`（`7cfe91c`）と `v0.40.0`（`a2d89f4`）で `streamCtl.isClosed` ガードと `disposeAsync()` が導入されたため撤去。
- `cmake/deps.cmake` の独自キャッシュ判定（`.fvp_pkg_name`）: 上流 `v0.41.0` で `.fvp-deps.sha256` と `FVP_DEPS_SHA256` によるキャッシュ検証・アトミック差し替えが導入されたため、上流機構へ移行。

## 上流からの改変点

### Windows の WASAPI 排他出力

- `MdkVideoPlayerPlatform.wasapiExclusiveOverride` を有効にすると、生成時に `onWasapiExclusiveFailure` を保存し、`prepare()` 前に排他出力を接続する。既定は無効。
- `windows/wasapi_exclusive_sink.cpp` は MDK の `null` バックエンドと `onFrame<AudioFrame>` を使い、既定デバイスに元のサンプルレートで出力する。音量とミュートはソフトウェアで反映する。音声トラック切替等でチャンネル数やサンプルレートが変化した場合は排他エンドポイントを開き直し、2ch 専用デバイスなどで多チャンネル形式が拒否された場合のみ元のサンプルレートを維持したまま ITU-R BS.775 係数でステレオダウンミックスする。
- 排他出力中の `Player.position` は WASAPI の再生時刻をミリ秒に換算して返す。
- `lib/src/callbacks.cpp` と `lib/src/player.dart` が一時停止、シーク（`beginSeek` / `onMediaStatus` / `completeSeek` によるシーク中旧フレーム破棄と PTS 不連続時の時計再同期）、破棄を MDK の操作前にシンクへ通知する。排他出力の失敗は `audio.wasapi_exclusive` イベントで伝え、呼び出し側が共有モードで開き直す。

### Windows ログの UTF-8 正規化と MSVC `/utf-8` 指定

- `lib/src/callbacks.cpp`: Windows の MDK ログが ACP で来た場合のみ UTF-8 へ変換し、`Dart_CObject_kString` の文字化け・例外を防ぐ。
- `windows/CMakeLists.txt`: MSVC ビルドへ `/utf-8` を追加。

### シーク処理の安定化と dispose 時の seek 待機

- `lib/src/video_player_mdk.dart`: `_seekFlags` から `inCache` を外し、MDK の初回 seek 失敗（`-1`）時に 50ms 後に 1 回だけ再試行する。
- `lib/src/video_player_mdk.dart`: 再生終端で MDK が `unloaded` / `stopped` になった後にシークされた場合、終端未満のターゲットなら `prepare(position: ...)` で一時停止状態として再ロードし、一時停止中のシークと同じく映像フレームと位置を更新する（再ロード中の過渡的な `playing` 状態通知は抑止する）。`lib/src/callbacks.cpp` の `MdkPrepare` でも WASAPI 排他シンクの時計を `pause(true)` + `seek(pos)` で同期する。
- `lib/src/player.dart`: `disposeAsync()` でポートを閉じる直前に保留中の `_seeked` 完了を最大 50ms 待ち、`postCObject error` ログノイズを防ぐ。

### FLAC 添付画像トラックの無効化

- `lib/src/flac_attached_picture.dart` / `lib/src/video_player_mdk.dart`: FLAC の 1 フレーム添付カバー画像トラックによる MDK の逆方向シークレースを回避するため、該当動画トラックを無効化する。

### プレイヤー生成前オーバーライド・デフォルトデコーダ取得・`audioBackends` オプション

- `lib/src/controller.dart` / `lib/src/video_player_mdk.dart`:
  - `getDefaultVideoDecoders()`: `registerWith` で確定したデフォルト動画デコーダ一覧を返す。
  - `MdkVideoPlayerPlatform.videoDecodersOverride` / `playerPropertyOverrides`: `prepare()` 前にデコーダやプロパティを差し替える静的オーバーライド。
  - `registerWith(options: {'audioBackends': [...]})`: `Player.audioBackends` を差し替えるオプション（本体からの iOS `['OpenAL']` 指定は撤回済み、将来の実験用に維持）。

### mdk-sdk の取得先を GitHub release `v0.41.0` 固定に変更

- `cmake/deps.cmake`: デフォルト URL を sourceforge nightly から GitHub release `v0.41.0`（Apple 側 `darwin/fvp/Package.swift` と一致）へ固定し、Windows アーカイブ名を `mdk-sdk-windows-x64-vs2026.7z` / `mdk-sdk-windows-vs2026.7z` に設定。
- デフォルト URL かつ `FVP_DEPS_SHA256` 未指定のときは `v0.41.0` リリースアセットの SHA-256 を既定適用し、旧バージョンキャッシュからの更新時に自動再取得・再展開させる。
- `mdk-sdk` 更新時は 10bit HEVC (Main10/P010) 動画の色表示を実機確認すること。

## 検証

```powershell
flutter test
flutter analyze lib/src/video_player_mdk.dart lib/src/player.dart lib/src/lib.dart lib/src/controller.dart lib/src/flac_attached_picture.dart test
```

### Windows 実機での排他出力テスト

親リポジトリの `app` で `flutter build windows --debug` を実行し、`sample/sample.flac` を用意する。
既定デバイスが 12345 Hz の排他出力をサポートしない環境で、`third_party/fvp` から次を実行する。
テストは一時停止中の FLAC の再生位置と、無音 WAV の再生で Dart に届く `AUDCLNT_E_UNSUPPORTED_FORMAT` を確認する。

```powershell
$env:PATH = (Resolve-Path ../../app/build/windows/x64/runner/Debug).Path + ';' + $env:PATH
flutter test test/wasapi_windows_smoke.dart --timeout 1m
```

PCM の直接コピー、ゲイン、平面形式の変換は C++ 単体で検証できる。
Visual Studio の x64 開発者用 PowerShell で `third_party/fvp` から実行する。
最後のコマンドは既定デバイスを占有して小音量で再生し、一時停止、シーク、再生中の二重取得拒否、停止後の再取得を調べる。

```powershell
$env:PATH = (Resolve-Path windows/mdk-sdk/bin/x64).Path + ';' + $env:PATH
cl /nologo /std:c++20 /EHsc /W4 /WX /wd4100 /utf-8 /Iwindows/mdk-sdk/include test/wasapi_exclusive_test.cpp /Fo"$env:TEMP/wasapi.obj" /Fe"$env:TEMP/wasapi.exe" /link windows/mdk-sdk/lib/x64/mdk.lib avrt.lib ole32.lib
& "$env:TEMP/wasapi.exe"
& "$env:TEMP/wasapi.exe" ../../sample/sample.flac ../../sample/sample.mp4
```
