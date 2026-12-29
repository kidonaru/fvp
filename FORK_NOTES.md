# fvp fork notes

- ベース: upstream master `b45f3e9411306c1e855813fc4a8718c1758ece3d` (`v0.41.0`)
- 対象リリース: pub.dev `fvp 0.41.0`
- fork: https://github.com/kidonaru/fvp
- 参照方法: 親リポジトリの `app/pubspec.yaml` から `dependency_overrides.fvp.path: ../third_party/fvp`

## 上流に取り込まれた旧パッチ（v0.41.0 更新時に撤去）

- `dispose` 後イベントの未捕捉例外対策（`disposable_event_controller.dart`）: 上流 `v0.39.1`（`7cfe91c`）と `v0.40.0`（`a2d89f4`）で `streamCtl.isClosed` ガードと `disposeAsync()` が導入されたため撤去。
- `cmake/deps.cmake` の独自キャッシュ判定（`.fvp_pkg_name`）: 上流 `v0.41.0` で `.fvp-deps.sha256` と `FVP_DEPS_SHA256` によるキャッシュ検証・アトミック差し替えが導入されたため、上流機構へ移行。

## 上流からの改変点

### Windows ログの UTF-8 正規化と MSVC `/utf-8` 指定

- `lib/src/callbacks.cpp`: Windows の MDK ログが ACP で来た場合のみ UTF-8 へ変換し、`Dart_CObject_kString` の文字化け・例外を防ぐ。
- `windows/CMakeLists.txt`: MSVC ビルドへ `/utf-8` を追加。

### シーク処理の安定化と dispose 時の seek 待機

- `lib/src/video_player_mdk.dart`: `_seekFlags` から `inCache` を外し、MDK の初回 seek 失敗（`-1`）時に 50ms 後に 1 回だけ再試行する。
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
flutter analyze lib/src/video_player_mdk.dart lib/src/player.dart lib/src/controller.dart lib/src/flac_attached_picture.dart test/flac_attached_picture_test.dart
```
