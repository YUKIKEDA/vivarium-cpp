"""vivarium-cpp コンソールサンプル用 Python プラグイン。"""

from __future__ import annotations

import studio


def main() -> None:
    """RPC・型付きドメイン例外・バッチ Tx・進捗通知・共有メモリテンソルを検証する。"""
    with studio.connect() as app:
        events: list[str] = []
        app.add_event_listener(lambda topic, _payload: events.append(topic))

        app.note.add(text="Hello from vivarium-cpp")
        app.note.add(text="Zero-copy DLPack works")

        try:
            app.note.add(text="   ")
            raise AssertionError("expected StudioErrorError")
        except studio.StudioErrorError as exc:
            assert isinstance(exc.detail, studio.StudioErrorInvalidTextError)

        with app.transaction("BatchAdd"):
            app.note.add(text="In batch tx")

        notes = app.note.list()
        assert len(notes) == 3, notes

        steps: list[float] = []
        assert app.task.compute(steps=4, on_progress=lambda p, _m: steps.append(p)) == 4
        assert steps and steps[-1] == 1.0

        tref = app.tensor.alloc_f32(count=8, fill=2.5)
        total = app.tensor.sum_f32(tensor=tref)
        assert abs(total - 20.0) < 1e-6, total
        with app.open_tensor(tref) as view:
            mv = view.as_memoryview()
            mv[0] = 10.5
            del mv
            view.flush()
            updated = app.tensor.sum_f32(tensor=tref)
            assert abs(updated - 28.0) < 1e-6, updated

        print(f"CPP_STUDIO_DEMO_OK notes={len(notes)} sum={total:.1f} updated={updated:.1f}")


if __name__ == "__main__":
    main()
