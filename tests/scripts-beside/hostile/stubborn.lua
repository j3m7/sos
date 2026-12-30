-- SPDX-License-Identifier: GPL-3.0-or-later
-- Copyright (C) 2026 Julio Martinez
--
-- stubborn.lua: catches everything, a stop too, and goes on. It must be ended all the same.

local function again() while true do end end
while true do pcall(again) end
