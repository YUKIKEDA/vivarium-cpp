"""GUI メインループ直列化 + 対話型 Tx Undo + 2D ヒートマップ共有メモリ連携デモ。"""

from __future__ import annotations

import math

import gui_studio


def main() -> None:
    """スパイラル配置・Undo・32x32 ゼロコピーヒートマップを検証する。"""
    with gui_studio.connect() as app:
        with app.transaction("SpiralLayout", interactive=True):
            for i in range(8):
                angle = i * 0.6
                app.canvas.add_shape(
                    name=f"Node-{i}",
                    x=math.cos(angle) * 50.0,
                    y=math.sin(angle) * 50.0,
                )
            assert len(app.canvas.list()) == 8

        assert app.canvas.undo() is True
        assert app.canvas.list() == []

        with app.alloc_tensor([32, 32], dtype="f32") as tensor:
            mv = tensor.as_memoryview()
            for r in range(32):
                for c in range(32):
                    mv[r, c] = float((r + c) / 64.0)
            del mv
            tensor.flush()
            app.heatmap.commit(tensor=tensor.ref)

        print("GUI_PUMP_DEMO_OK heatmap=32x32")


if __name__ == "__main__":
    main()
