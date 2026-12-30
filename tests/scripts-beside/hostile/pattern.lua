-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- pattern.lua: one call into the C library that takes for ever. Ends only by a stop.

print((("a"):rep(9999):find((".-"):rep(9) .. "b")))
