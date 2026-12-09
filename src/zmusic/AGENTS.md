# Z-MUSIC v2

- MML の変換や ZMD2 の再生を変更するときは、`reference/zmusic2/` の原版を照合する。
- MML から命令を出力する処理は `unified/mml_compile.s`、再生中の命令処理は `unified/interrupt.s`、初期値と共通コマンドは `unified/zmusic.s` を参照する。
- 未実装の命令を追加するときは、原版のバイト列、引数、既定値と実行時の効果を移植する。タイミングを変更するときは、可能なら同じ ZMS を原版でコンパイルし、各トラックの発音位置と音長を比較する。
