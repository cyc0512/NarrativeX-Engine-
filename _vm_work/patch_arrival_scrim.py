#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""抵达页压暗分组：家背景本身已带光感，统一压 90 会把它压灰。
家（bg_home_*）降到 40，其余维持 90 不动。"""
from pathlib import Path

Q = Path("src/qt_main.cpp")
q = Q.read_text(encoding="utf-8")

old_ctor = """    void setBackground(const QString& path) {
        pix_ = QPixmap(path);
        update();
    }"""
new_ctor = """    void setBackground(const QString& path) {
        pix_ = QPixmap(path);
        // 家四时刻是「白天也要看得见阳光」的图，整屏压 90 会压成灰；给家单独一档。
        scrimAlpha_ = path.contains(QStringLiteral("bg_home_")) ? 40 : 90;
        update();
    }"""
assert q.count(old_ctor) == 1, f"ctor={q.count(old_ctor)}"
q = q.replace(old_ctor, new_ctor, 1)

old_fill = "        p.fillRect(rect(), QColor(12, 14, 22, 90));"
new_fill = "        p.fillRect(rect(), QColor(12, 14, 22, scrimAlpha_));"
assert q.count(old_fill) == 1, f"fill={q.count(old_fill)}"
q = q.replace(old_fill, new_fill, 1)

old_mem = """private:
    QPixmap pix_;
};"""
new_mem = """private:
    QPixmap pix_;
    int scrimAlpha_ = 90;
};"""
assert q.count(old_mem) == 1, f"mem={q.count(old_mem)}"
q = q.replace(old_mem, new_mem, 1)

Q.write_text(q, encoding="utf-8")
print("抵达页压暗分组已接入")

