-- blsys.lua: the integral boundary layer equations, from XFOIL's xblsys.f (TRCHEK2, AXSET, BLPRV,
-- BLKIN, BLVAR, BLMID, TRDIF, BLDIF, BLSYS, TESYS and the closure correlations) and xsolve.f
-- (GAUSS). Mark Drela, GPL-2.0-or-later.
--
-- Like XFOIL's common blocks, the module keeps one working state, M:
--   M.s1, M.s2    the "1" (upstream) and "2" (current) stations of the interval: primary
--                 variables x, u, t, d, s, ampl, dw and every secondary variable with its
--                 derivatives (hk, hk_t, hk_d, hk_u, hk_ms, ...), as XBL.INC's COM1 and COM2
--   M.vs1, M.vs2  the 4x5 Jacobian blocks of the interval's equations, M.vsrez the residuals,
--                 M.vsm, M.vsr, M.vsx their derivatives wrt Mach^2, Re and the trip position
--   M.simi, M.tran, M.turb, M.wake    which kind of interval it is
--   M.xt and M.xt_* the transition point and its sensitivities
-- and the flow parameters set by setflow. Only one boundary layer is solved at a time.

local exp, log, sqrt, abs, max, min = math.exp, math.log, math.sqrt, math.abs, math.max, math.min

local M = {}

-- BLPAR.INC (BLPINI)
local SCCON, GACON, GBCON, GCCON, DLCON = 5.6, 6.70, 0.75, 18.0, 0.9
local CTRCON, CTRCEX, DUXCON = 1.8, 3.3, 1.0
local CTCON = 0.5 / (GACON * GACON * GBCON)
local CFFAC = 1.0

local function tanh(x)
  local e = exp(-2.0 * abs(x))
  local t = (1.0 - e) / (1.0 + e)
  if x < 0 then return -t end
  return t
end

-- the names of a station's variables (XBL.INC's COM1/COM2, in order)
local NAMES = {
  "x", "u", "t", "d", "s", "ampl", "u_uei", "u_ms", "dw",
  "h", "h_t", "h_d",
  "m", "m_u", "m_ms",
  "r", "r_u", "r_ms",
  "v", "v_u", "v_ms", "v_re",
  "hk", "hk_u", "hk_t", "hk_d", "hk_ms",
  "hs", "hs_u", "hs_t", "hs_d", "hs_ms", "hs_re",
  "hc", "hc_u", "hc_t", "hc_d", "hc_ms",
  "rt", "rt_u", "rt_t", "rt_ms", "rt_re",
  "cf", "cf_u", "cf_t", "cf_d", "cf_ms", "cf_re",
  "di", "di_u", "di_t", "di_d", "di_s", "di_ms", "di_re",
  "us", "us_u", "us_t", "us_d", "us_ms", "us_re",
  "cq", "cq_u", "cq_t", "cq_d", "cq_ms", "cq_re",
  "de", "de_u", "de_t", "de_d", "de_ms",
}
local NCOM = #NAMES

local function station()
  local s = {}
  for i = 1, NCOM do s[NAMES[i]] = 0.0 end
  return s
end

-- copies station a's variables into b
local function copy(a, b)
  for i = 1, NCOM do local k = NAMES[i]; b[k] = a[k] end
end
M.copy = copy

local function block()
  local b = {}
  for k = 1, 4 do b[k] = { 0.0, 0.0, 0.0, 0.0, 0.0 } end
  return b
end

local S1, S2 = station(), station()
local C1SAV, C2SAV = station(), station()
M.s1, M.s2 = S1, S2
local VS1, VS2 = block(), block()
local VSREZ, VSR, VSM, VSX = { 0.0, 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0, 0.0 }, { 0.0, 0.0, 0.0, 0.0 },
  { 0.0, 0.0, 0.0, 0.0 }
M.vs1, M.vs2, M.vsrez, M.vsr, M.vsm, M.vsx = VS1, VS2, VSREZ, VSR, VSM, VSX

-- the midpoint skin friction (V_VARA)
local CFM, CFM_MS, CFM_RE, CFM_U1, CFM_T1, CFM_D1, CFM_U2, CFM_T2, CFM_D2

M.simi, M.tran, M.turb, M.wake = false, false, false, false
M.trforc, M.trfree = false, false
M.bule, M.xiforc, M.amcrit, M.idampv = 1.0, 0.0, 9.0, 0
M.xt = 0.0
M.xt_a1, M.xt_ms, M.xt_re, M.xt_xf = 0.0, 0.0, 0.0, 0.0
M.xt_x1, M.xt_t1, M.xt_d1, M.xt_u1 = 0.0, 0.0, 0.0, 0.0
M.xt_x2, M.xt_t2, M.xt_d2, M.xt_u2 = 0.0, 0.0, 0.0, 0.0

-- Zeros what is carried from one solve to the next, as a fresh XFOIL starts: values a station
-- reads before it sets them (the first station of a march, transition) come from the last solve.
function M.reset()
  for i = 1, NCOM do
    local k = NAMES[i]
    S1[k], S2[k], C1SAV[k], C2SAV[k] = 0.0, 0.0, 0.0, 0.0
  end
  for k = 1, 4 do
    for l = 1, 5 do VS1[k][l], VS2[k][l] = 0.0, 0.0 end
    VSREZ[k], VSR[k], VSM[k], VSX[k] = 0.0, 0.0, 0.0, 0.0
  end
  CFM, CFM_MS, CFM_RE, CFM_U1, CFM_T1, CFM_D1, CFM_U2, CFM_T2, CFM_D2 = 0.0, 0.0, 0.0, 0.0, 0.0,
    0.0, 0.0, 0.0, 0.0
  M.simi, M.tran, M.turb, M.wake = false, false, false, false
  M.trforc, M.trfree = false, false
  M.xt = 0.0
  M.xt_a1, M.xt_ms, M.xt_re, M.xt_xf = 0.0, 0.0, 0.0, 0.0
  M.xt_x1, M.xt_t1, M.xt_d1, M.xt_u1 = 0.0, 0.0, 0.0, 0.0
  M.xt_x2, M.xt_t2, M.xt_d2, M.xt_u2 = 0.0, 0.0, 0.0, 0.0
end

-- Sets the flow parameters (the V_VAR part of SETBL) for freestream Mach minf, speed qinf,
-- Karman-Tsien parameter tklam (and its derivative wrt Mach^2), and Reynolds number reinf.
function M.setflow(minf, qinf, tklam, tkl_msq, reinf)
  local gm1 = 0.4
  M.gambl, M.gm1bl = 1.4, gm1
  M.qinfbl, M.tkbl, M.tkbl_ms = qinf, tklam, tkl_msq
  local den = 1.0 + 0.5 * gm1 * minf * minf
  M.rstbl = den ^ (1.0 / gm1)
  M.rstbl_ms = 0.5 * M.rstbl / den
  M.hstinv = gm1 * (minf / qinf) ^ 2 / den
  M.hstinv_ms = gm1 * (1.0 / qinf) ^ 2 / den - 0.5 * gm1 * M.hstinv / den
  local herat = 1.0 - 0.5 * qinf * qinf * M.hstinv
  local herat_ms = -0.5 * qinf * qinf * M.hstinv_ms
  M.hvrat = 0.0
  local hv = M.hvrat
  M.reybl = reinf * sqrt(herat * herat * herat) * (1.0 + hv) / (herat + hv)
  M.reybl_re = sqrt(herat * herat * herat) * (1.0 + hv) / (herat + hv)
  M.reybl_ms = M.reybl * (1.5 / herat - 1.0 / (herat + hv)) * herat_ms
end

---------------------------------------------------------------------------------------------
-- closure correlations

-- kinematic shape parameter (Whitfield)
local function hkin(h, msq)
  local d = 1.0 + 0.113 * msq
  local hk = (h - 0.29 * msq) / d
  return hk, 1.0 / d, (-0.29 - 0.113 * hk) / d
end
M.hkin = hkin

-- laminar dissipation 2 CD/H* (Falkner-Skan)
local function dil(hk, rt)
  local di, di_hk
  if hk < 4.0 then
    local a = 4.0 - hk
    local a4s = a * a * a * a * sqrt(a)
    di = (0.00205 * a4s * a + 0.207) / rt
    di_hk = (-0.00205 * 5.5 * a4s) / rt
  else
    local hkb = hk - 4.0
    local den = 1.0 + 0.02 * hkb * hkb
    di = (-0.0016 * hkb * hkb / den + 0.207) / rt
    di_hk = (-0.0016 * 2.0 * hkb * (1.0 / den - 0.02 * hkb * hkb / (den * den))) / rt
  end
  return di, di_hk, -di / rt
end

-- laminar H* correlation
local function hsl(hk, rt, msq)
  local hs, hs_hk
  if hk < 4.35 then
    local tmp = hk - 4.35
    local hk1 = hk + 1.0
    hs = 0.0111 * tmp * tmp / hk1 - 0.0278 * tmp * tmp * tmp / hk1 + 1.528
       - 0.0002 * (tmp * hk) * (tmp * hk)
    hs_hk = 0.0111 * (2.0 * tmp - tmp * tmp / hk1) / hk1
          - 0.0278 * (3.0 * tmp * tmp - tmp * tmp * tmp / hk1) / hk1
          - 0.0002 * 2.0 * tmp * hk * (tmp + hk)
  else
    local hs2 = 0.015
    hs = hs2 * (hk - 4.35) * (hk - 4.35) / hk + 1.528
    hs_hk = hs2 * 2.0 * (hk - 4.35) / hk - hs2 * (hk - 4.35) * (hk - 4.35) / (hk * hk)
  end
  return hs, hs_hk, 0.0, 0.0
end

-- laminar wake dissipation
local function dilw(hk, rt)
  local hs, hs_hk, hs_rt = hsl(hk, rt, 0.0)
  local a = 1.0 - 1.0 / hk
  local rcd = 1.10 * a * a / hk
  local rcd_hk = -1.10 * a * 2.0 / (hk * hk * hk) - rcd / hk
  local di = 2.0 * rcd / (hs * rt)
  return di, 2.0 * rcd_hk / (hs * rt) - (di / hs) * hs_hk, -di / rt - (di / hs) * hs_rt
end

-- laminar skin friction (Falkner-Skan)
local function cfl(hk, rt, msq)
  local cf, cf_hk
  if hk < 5.5 then
    local a = 5.5 - hk
    local tmp = a * a * a / (hk + 1.0)
    cf = (0.0727 * tmp - 0.07) / rt
    cf_hk = (-0.0727 * tmp * 3.0 / a - 0.0727 * tmp / (hk + 1.0)) / rt
  else
    local tmp = 1.0 - 1.0 / (hk - 4.5)
    cf = (0.015 * tmp * tmp - 0.07) / rt
    cf_hk = (0.015 * tmp * 2.0 / ((hk - 4.5) * (hk - 4.5))) / rt
  end
  return cf, cf_hk, -cf / rt, 0.0
end

-- turbulent H* correlation
local function hst(hk, rt, msq)
  local HSMIN, DHSINF = 1.500, 0.015
  local ho, ho_rt
  if rt > 400.0 then
    ho, ho_rt = 3.0 + 400.0 / rt, -400.0 / (rt * rt)
  else
    ho, ho_rt = 4.0, 0.0
  end
  local rtz, rtz_rt
  if rt > 200.0 then rtz, rtz_rt = rt, 1.0 else rtz, rtz_rt = 200.0, 0.0 end
  local hs, hs_hk, hs_rt
  if hk < ho then
    -- attached branch
    local hr = (ho - hk) / (ho - 1.0)
    local hr_hk = -1.0 / (ho - 1.0)
    local hr_rt = (1.0 - hr) / (ho - 1.0) * ho_rt
    local c = 2.0 - HSMIN - 4.0 / rtz
    hs = c * hr * hr * 1.5 / (hk + 0.5) + HSMIN + 4.0 / rtz
    hs_hk = -c * hr * hr * 1.5 / ((hk + 0.5) * (hk + 0.5)) + c * hr * 2.0 * 1.5 / (hk + 0.5) * hr_hk
    hs_rt = c * hr * 2.0 * 1.5 / (hk + 0.5) * hr_rt
          + (hr * hr * 1.5 / (hk + 0.5) - 1.0) * 4.0 / (rtz * rtz) * rtz_rt
  else
    -- separated branch
    local grt = log(rtz)
    local hdif = hk - ho
    local rtmp = hk - ho + 4.0 / grt
    local htmp = 0.007 * grt / (rtmp * rtmp) + DHSINF / hk
    local htmp_hk = -0.014 * grt / (rtmp * rtmp * rtmp) - DHSINF / (hk * hk)
    local htmp_rt = -0.014 * grt / (rtmp * rtmp * rtmp) * (-ho_rt - 4.0 / (grt * grt) / rtz * rtz_rt)
                  + 0.007 / (rtmp * rtmp) / rtz * rtz_rt
    hs = hdif * hdif * htmp + HSMIN + 4.0 / rtz
    hs_hk = hdif * 2.0 * htmp + hdif * hdif * htmp_hk
    hs_rt = hdif * hdif * htmp_rt - 4.0 / (rtz * rtz) * rtz_rt + hdif * 2.0 * htmp * (-ho_rt)
  end
  -- Whitfield's compressibility correction
  local fm = 1.0 + 0.014 * msq
  hs = (hs + 0.028 * msq) / fm
  return hs, hs_hk / fm, hs_rt / fm, 0.028 / fm - 0.014 * hs / fm
end

-- turbulent skin friction (Coles)
local function cft(hk, rt, msq)
  local gm1 = 0.4
  local fc = sqrt(1.0 + 0.5 * gm1 * msq)
  local grt = log(rt / fc)
  grt = max(grt, 3.0)
  local gex = -1.74 - 0.31 * hk
  local arg = max(-20.0, -1.33 * hk)
  local thk = tanh(4.0 - hk / 0.875)
  local cfo = CFFAC * 0.3 * exp(arg) * (grt / 2.3026) ^ gex
  local cf = (cfo + 1.1e-4 * (thk - 1.0)) / fc
  local cf_hk = (-1.33 * cfo - 0.31 * log(grt / 2.3026) * cfo - 1.1e-4 * (1.0 - thk * thk) / 0.875) / fc
  local cf_rt = gex * cfo / (fc * grt) / rt
  local cf_msq = gex * cfo / (fc * grt) * (-0.25 * gm1 / (fc * fc)) - 0.25 * gm1 * cf / (fc * fc)
  return cf, cf_hk, cf_rt, cf_msq
end

-- density shape parameter (Whitfield)
local function hct(hk, msq)
  local a = hk - 0.8
  return msq * (0.064 / a + 0.251), msq * (-0.064 / (a * a)), 0.064 / a + 0.251
end

-- envelope e^n amplification rate dN/dx and its derivatives (DAMPL)
local function dampl(hk, th, rt)
  local DGR = 0.08
  local hmi = 1.0 / (hk - 1.0)
  local hmi_hk = -hmi * hmi
  local aa = 2.492 * hmi ^ 0.43
  local aa_hk = (aa / hmi) * 0.43 * hmi_hk
  local bb = tanh(14.0 * hmi - 9.24)
  local bb_hk = (1.0 - bb * bb) * 14.0 * hmi_hk
  local grcrit = aa + 0.7 * (bb + 1.0)
  local grc_hk = aa_hk + 0.7 * bb_hk
  local gr = log(rt, 10)
  local gr_rt = 1.0 / (2.3025851 * rt)
  if gr < grcrit - DGR then return 0.0, 0.0, 0.0, 0.0 end
  local rnorm = (gr - (grcrit - DGR)) / (2.0 * DGR)
  local rn_hk = -grc_hk / (2.0 * DGR)
  local rn_rt = gr_rt / (2.0 * DGR)
  local rfac, rfac_hk, rfac_rt
  if rnorm >= 1.0 then
    rfac, rfac_hk, rfac_rt = 1.0, 0.0, 0.0
  else
    rfac = 3.0 * rnorm * rnorm - 2.0 * rnorm * rnorm * rnorm
    local rfac_rn = 6.0 * rnorm - 6.0 * rnorm * rnorm
    rfac_hk, rfac_rt = rfac_rn * rn_hk, rfac_rn * rn_rt
  end
  local arg = 3.87 * hmi - 2.52
  local arg_hk = 3.87 * hmi_hk
  local ex = exp(-arg * arg)
  local ex_hk = ex * (-2.0 * arg * arg_hk)
  local dadr = 0.028 * (hk - 1.0) - 0.0345 * ex
  local dadr_hk = 0.028 - 0.0345 * ex_hk
  local af = -0.05 + 2.7 * hmi - 5.5 * hmi * hmi + 3.0 * hmi * hmi * hmi
  local af_hmi = 2.7 - 11.0 * hmi + 9.0 * hmi * hmi
  local af_hk = af_hmi * hmi_hk
  local ax = (af * dadr / th) * rfac
  local ax_hk = (af_hk * dadr / th + af * dadr_hk / th) * rfac + (af * dadr / th) * rfac_hk
  return ax, ax_hk, -ax / th, (af * dadr / th) * rfac_rt
end

-- the modified envelope method (DAMPL2), for separated profiles
local function dampl2(hk, th, rt)
  local DGR, HK1, HK2 = 0.08, 3.5, 4.0
  local hmi = 1.0 / (hk - 1.0)
  local hmi_hk = -hmi * hmi
  local aa = 2.492 * hmi ^ 0.43
  local aa_hk = (aa / hmi) * 0.43 * hmi_hk
  local bb = tanh(14.0 * hmi - 9.24)
  local bb_hk = (1.0 - bb * bb) * 14.0 * hmi_hk
  local grc = aa + 0.7 * (bb + 1.0)
  local grc_hk = aa_hk + 0.7 * bb_hk
  local gr = log(rt, 10)
  local gr_rt = 1.0 / (2.3025851 * rt)
  local ax, ax_hk, ax_th, ax_rt
  if gr < grc - DGR then
    ax, ax_hk, ax_th, ax_rt = 0.0, 0.0, 0.0, 0.0
  else
    local rnorm = (gr - (grc - DGR)) / (2.0 * DGR)
    local rn_hk = -grc_hk / (2.0 * DGR)
    local rn_rt = gr_rt / (2.0 * DGR)
    local rfac, rfac_hk, rfac_rt
    if rnorm >= 1.0 then
      rfac, rfac_hk, rfac_rt = 1.0, 0.0, 0.0
    else
      rfac = 3.0 * rnorm * rnorm - 2.0 * rnorm * rnorm * rnorm
      local rfac_rn = 6.0 * rnorm - 6.0 * rnorm * rnorm
      rfac_hk, rfac_rt = rfac_rn * rn_hk, rfac_rn * rn_rt
    end
    local arg = 3.87 * hmi - 2.52
    local arg_hk = 3.87 * hmi_hk
    local ex = exp(-arg * arg)
    local ex_hk = ex * (-2.0 * arg * arg_hk)
    local dadr = 0.028 * (hk - 1.0) - 0.0345 * ex
    local dadr_hk = 0.028 - 0.0345 * ex_hk
    local brg = -20.0 * hmi
    local af = -0.05 + 2.7 * hmi - 5.5 * hmi * hmi + 3.0 * hmi * hmi * hmi + 0.1 * exp(brg)
    local af_hmi = 2.7 - 11.0 * hmi + 9.0 * hmi * hmi - 2.0 * exp(brg)
    local af_hk = af_hmi * hmi_hk
    ax = (af * dadr / th) * rfac
    ax_hk = (af_hk * dadr / th + af * dadr_hk / th) * rfac + (af * dadr / th) * rfac_hk
    ax_th = -ax / th
    ax_rt = (af * dadr / th) * rfac_rt
  end
  if hk < HK1 then return ax, ax_hk, ax_th, ax_rt end

  local hnorm = (hk - HK1) / (HK2 - HK1)
  local hn_hk = 1.0 / (HK2 - HK1)
  local hfac, hf_hk
  if hnorm >= 1.0 then
    hfac, hf_hk = 1.0, 0.0
  else
    hfac = 3.0 * hnorm * hnorm - 2.0 * hnorm * hnorm * hnorm
    hf_hk = (6.0 * hnorm - 6.0 * hnorm * hnorm) * hn_hk
  end
  local ax1, ax1_hk, ax1_th, ax1_rt = ax, ax_hk, ax_th, ax_rt
  local gr0 = 0.30 + 0.35 * exp(-0.15 * (hk - 5.0))
  local gr0_hk = -0.35 * exp(-0.15 * (hk - 5.0)) * 0.15
  local tnr = tanh(1.2 * (gr - gr0))
  local tnr_rt = (1.0 - tnr * tnr) * 1.2 * gr_rt
  local tnr_hk = -(1.0 - tnr * tnr) * 1.2 * gr0_hk
  local h1 = hk - 1.0
  local sh1 = sqrt(h1)
  local ax2 = (0.086 * tnr - 0.25 / (h1 * sh1)) / th
  local ax2_hk = (0.086 * tnr_hk + 1.5 * 0.25 / (h1 * h1 * sh1)) / th
  local ax2_rt = (0.086 * tnr_rt) / th
  local ax2_th = -ax2 / th
  if ax2 < 0.0 then ax2, ax2_hk, ax2_rt, ax2_th = 0.0, 0.0, 0.0, 0.0 end
  ax = hfac * ax2 + (1.0 - hfac) * ax1
  ax_hk = hfac * ax2_hk + (1.0 - hfac) * ax1_hk + hf_hk * (ax2 - ax1)
  ax_rt = hfac * ax2_rt + (1.0 - hfac) * ax1_rt
  ax_th = hfac * ax2_th + (1.0 - hfac) * ax1_th
  return ax, ax_hk, ax_th, ax_rt
end

-- Average amplification rate over the interval 1..2 (AXSET, second-order rms version).
-- Returns ax, ax_hk1, ax_t1, ax_rt1, ax_a1, ax_hk2, ax_t2, ax_rt2, ax_a2.
local function axset(hk1, t1, rt1, a1, hk2, t2, rt2, a2, acrit, idampv)
  local damp = idampv == 0 and dampl or dampl2
  local ax1, ax1_hk1, ax1_t1, ax1_rt1 = damp(hk1, t1, rt1)
  local ax2, ax2_hk2, ax2_t2, ax2_rt2 = damp(hk2, t2, rt2)
  local axsq = 0.5 * (ax1 * ax1 + ax2 * ax2)
  local axa, axa_ax1, axa_ax2
  if axsq <= 0.0 then
    axa, axa_ax1, axa_ax2 = 0.0, 0.0, 0.0
  else
    axa = sqrt(axsq)
    axa_ax1, axa_ax2 = 0.5 * ax1 / axa, 0.5 * ax2 / axa
  end
  -- small additional term to ensure dN/dx > 0 near N = Ncrit
  local arg = min(20.0 * (acrit - 0.5 * (a1 + a2)), 20.0)
  local exn, exn_a1, exn_a2
  if arg <= 0.0 then
    exn, exn_a1, exn_a2 = 1.0, 0.0, 0.0
  else
    exn = exp(-arg)
    exn_a1 = 20.0 * 0.5 * exn
    exn_a2 = exn_a1
  end
  local dax = exn * 0.002 / (t1 + t2)
  local dax_a1 = exn_a1 * 0.002 / (t1 + t2)
  local dax_a2 = exn_a2 * 0.002 / (t1 + t2)
  local dax_t = -dax / (t1 + t2)
  return axa + dax,
    axa_ax1 * ax1_hk1, axa_ax1 * ax1_t1 + dax_t, axa_ax1 * ax1_rt1, dax_a1,
    axa_ax2 * ax2_hk2, axa_ax2 * ax2_t2 + dax_t, axa_ax2 * ax2_rt2, dax_a2
end

---------------------------------------------------------------------------------------------
-- station variables

-- Sets the primary "2" variables (BLPRV).
function M.blprv(xsi, ami, cti, thi, dsi, dswaki, uei)
  local s = S2
  s.x, s.ampl, s.s, s.t = xsi, ami, cti, thi
  s.d = dsi - dswaki
  s.dw = dswaki
  local tk, q = M.tkbl, M.qinfbl
  local uq = uei / q
  local den = 1.0 - tk * uq * uq
  local u2 = uei * (1.0 - tk) / den
  s.u = u2
  s.u_uei = (1.0 + tk * (2.0 * u2 * uei / (q * q) - 1.0)) / den
  s.u_ms = (u2 * uq * uq - uei) * M.tkbl_ms / den
end

-- The turbulence-independent secondary "2" variables (BLKIN).
local function blkin()
  local s = S2
  local u2, t2 = s.u, s.t
  local hstinv, hstinv_ms, gm1 = M.hstinv, M.hstinv_ms, M.gm1bl
  local den = gm1 * (1.0 - 0.5 * u2 * u2 * hstinv)
  local m2 = u2 * u2 * hstinv / den
  local tr2 = 1.0 + 0.5 * gm1 * m2
  local m2_u2 = 2.0 * m2 * tr2 / u2
  local m2_ms = u2 * u2 * tr2 / den * hstinv_ms
  s.m, s.m_u, s.m_ms = m2, m2_u2, m2_ms
  local trp = tr2 ^ (-1.0 / gm1)
  local r2 = M.rstbl * trp
  s.r = r2
  s.r_u = -r2 / tr2 * 0.5 * m2_u2
  s.r_ms = -r2 / tr2 * 0.5 * m2_ms + M.rstbl_ms * trp
  local h2 = s.d / t2
  s.h, s.h_d, s.h_t = h2, 1.0 / t2, -h2 / t2
  local herat = 1.0 - 0.5 * u2 * u2 * hstinv
  local he_u2 = -u2 * hstinv
  local he_ms = -0.5 * u2 * u2 * hstinv_ms
  local hv, reybl = M.hvrat, M.reybl
  local v2 = sqrt(herat * herat * herat) * (1.0 + hv) / (herat + hv) / reybl
  local v2_he = v2 * (1.5 / herat - 1.0 / (herat + hv))
  local v2_u2 = v2_he * he_u2
  local v2_ms = -v2 / reybl * M.reybl_ms + v2_he * he_ms
  local v2_re = -v2 / reybl * M.reybl_re
  s.v, s.v_u, s.v_ms, s.v_re = v2, v2_u2, v2_ms, v2_re
  local hk2, hk2_h2, hk2_m2 = hkin(h2, m2)
  s.hk = hk2
  s.hk_u = hk2_m2 * m2_u2
  s.hk_t = hk2_h2 * s.h_t
  s.hk_d = hk2_h2 * s.h_d
  s.hk_ms = hk2_m2 * m2_ms
  local rt2 = r2 * u2 * t2 / v2
  s.rt = rt2
  s.rt_u = rt2 * (1.0 / u2 + s.r_u / r2 - v2_u2 / v2)
  s.rt_t = rt2 / t2
  s.rt_ms = rt2 * (s.r_ms / r2 - v2_ms / v2)
  s.rt_re = rt2 * (-v2_re / v2)
end
M.blkin = blkin

-- All the secondary "2" variables and their derivatives (BLVAR). ityp: 1 laminar,
-- 2 turbulent, 3 turbulent wake.
local function blvar(ityp)
  local s = S2
  if ityp == 3 then s.hk = max(s.hk, 1.00005) else s.hk = max(s.hk, 1.05000) end
  local hk2, rt2, m2, h2 = s.hk, s.rt, s.m, s.h
  local hk2_u2, hk2_t2, hk2_d2, hk2_ms = s.hk_u, s.hk_t, s.hk_d, s.hk_ms
  local rt2_u2, rt2_t2, rt2_ms, rt2_re = s.rt_u, s.rt_t, s.rt_ms, s.rt_re
  local m2_u2, m2_ms = s.m_u, s.m_ms
  local h2_t2, h2_d2 = s.h_t, s.h_d

  -- density thickness shape parameter H**
  local hc2, hc2_hk2, hc2_m2 = hct(hk2, m2)
  s.hc = hc2
  s.hc_u = hc2_hk2 * hk2_u2 + hc2_m2 * m2_u2
  s.hc_t = hc2_hk2 * hk2_t2
  s.hc_d = hc2_hk2 * hk2_d2
  s.hc_ms = hc2_hk2 * hk2_ms + hc2_m2 * m2_ms

  -- KE thickness shape parameter H*
  local hs2, hs2_hk2, hs2_rt2, hs2_m2
  if ityp == 1 then
    hs2, hs2_hk2, hs2_rt2, hs2_m2 = hsl(hk2, rt2, m2)
  else
    hs2, hs2_hk2, hs2_rt2, hs2_m2 = hst(hk2, rt2, m2)
  end
  local hs2_u2 = hs2_hk2 * hk2_u2 + hs2_rt2 * rt2_u2 + hs2_m2 * m2_u2
  local hs2_t2 = hs2_hk2 * hk2_t2 + hs2_rt2 * rt2_t2
  local hs2_d2 = hs2_hk2 * hk2_d2
  local hs2_ms = hs2_hk2 * hk2_ms + hs2_rt2 * rt2_ms + hs2_m2 * m2_ms
  local hs2_re = hs2_rt2 * rt2_re
  s.hs, s.hs_u, s.hs_t, s.hs_d, s.hs_ms, s.hs_re = hs2, hs2_u2, hs2_t2, hs2_d2, hs2_ms, hs2_re

  -- normalized slip velocity Us
  local us2 = 0.5 * hs2 * (1.0 - (hk2 - 1.0) / (GBCON * h2))
  local us2_hs2 = 0.5 * (1.0 - (hk2 - 1.0) / (GBCON * h2))
  local us2_hk2 = 0.5 * hs2 * (-1.0 / (GBCON * h2))
  local us2_h2 = 0.5 * hs2 * (hk2 - 1.0) / (GBCON * h2 * h2)
  local us2_u2 = us2_hs2 * hs2_u2 + us2_hk2 * hk2_u2
  local us2_t2 = us2_hs2 * hs2_t2 + us2_hk2 * hk2_t2 + us2_h2 * h2_t2
  local us2_d2 = us2_hs2 * hs2_d2 + us2_hk2 * hk2_d2 + us2_h2 * h2_d2
  local us2_ms = us2_hs2 * hs2_ms + us2_hk2 * hk2_ms
  local us2_re = us2_hs2 * hs2_re
  if ityp <= 2 and us2 > 0.95 then
    us2, us2_u2, us2_t2, us2_d2, us2_ms, us2_re = 0.98, 0.0, 0.0, 0.0, 0.0, 0.0
  end
  if ityp == 3 and us2 > 0.99995 then
    us2, us2_u2, us2_t2, us2_d2, us2_ms, us2_re = 0.99995, 0.0, 0.0, 0.0, 0.0, 0.0
  end
  s.us, s.us_u, s.us_t, s.us_d, s.us_ms, s.us_re = us2, us2_u2, us2_t2, us2_d2, us2_ms, us2_re

  -- equilibrium wake layer shear coefficient (Ctau)EQ ** 1/2
  local hkc, hkc_hk2, hkc_rt2 = hk2 - 1.0, 1.0, 0.0
  if ityp == 2 then
    hkc = hk2 - 1.0 - GCCON / rt2
    hkc_hk2 = 1.0
    hkc_rt2 = GCCON / (rt2 * rt2)
    if hkc < 0.01 then hkc, hkc_hk2, hkc_rt2 = 0.01, 0.0, 0.0 end
  end
  local hkb = hk2 - 1.0
  local usb = 1.0 - us2
  local q = CTCON * hs2 * hkb * hkc * hkc / (usb * h2 * hk2 * hk2)
  local cq2 = sqrt(q)
  local cq2_hs2 = CTCON * hkb * hkc * hkc / (usb * h2 * hk2 * hk2) * 0.5 / cq2
  local cq2_us2 = q / usb * 0.5 / cq2
  local cq2_hk2 = CTCON * hs2 * hkc * hkc / (usb * h2 * hk2 * hk2) * 0.5 / cq2
                - CTCON * hs2 * hkb * hkc * hkc / (usb * h2 * hk2 * hk2 * hk2) * 2.0 * 0.5 / cq2
                + CTCON * hs2 * hkb * hkc / (usb * h2 * hk2 * hk2) * 2.0 * 0.5 / cq2 * hkc_hk2
  local cq2_rt2 = CTCON * hs2 * hkb * hkc / (usb * h2 * hk2 * hk2) * 2.0 * 0.5 / cq2 * hkc_rt2
  local cq2_h2 = -q / h2 * 0.5 / cq2
  s.cq = cq2
  s.cq_u = cq2_hs2 * hs2_u2 + cq2_us2 * us2_u2 + cq2_hk2 * hk2_u2 + cq2_rt2 * rt2_u2
  s.cq_t = cq2_hs2 * hs2_t2 + cq2_us2 * us2_t2 + cq2_hk2 * hk2_t2 + cq2_h2 * h2_t2 + cq2_rt2 * rt2_t2
  s.cq_d = cq2_hs2 * hs2_d2 + cq2_us2 * us2_d2 + cq2_hk2 * hk2_d2 + cq2_h2 * h2_d2
  s.cq_ms = cq2_hs2 * hs2_ms + cq2_us2 * us2_ms + cq2_hk2 * hk2_ms + cq2_rt2 * rt2_ms
  s.cq_re = cq2_hs2 * hs2_re + cq2_us2 * us2_re + cq2_rt2 * rt2_re

  -- skin friction
  local cf2, cf2_hk2, cf2_rt2, cf2_m2
  if ityp == 3 then
    cf2, cf2_hk2, cf2_rt2, cf2_m2 = 0.0, 0.0, 0.0, 0.0
  elseif ityp == 1 then
    cf2, cf2_hk2, cf2_rt2, cf2_m2 = cfl(hk2, rt2, m2)
  else
    cf2, cf2_hk2, cf2_rt2, cf2_m2 = cft(hk2, rt2, m2)
    local l, l_hk, l_rt, l_m = cfl(hk2, rt2, m2)
    if l > cf2 then cf2, cf2_hk2, cf2_rt2, cf2_m2 = l, l_hk, l_rt, l_m end
  end
  s.cf = cf2
  s.cf_u = cf2_hk2 * hk2_u2 + cf2_rt2 * rt2_u2 + cf2_m2 * m2_u2
  s.cf_t = cf2_hk2 * hk2_t2 + cf2_rt2 * rt2_t2
  s.cf_d = cf2_hk2 * hk2_d2
  s.cf_ms = cf2_hk2 * hk2_ms + cf2_rt2 * rt2_ms + cf2_m2 * m2_ms
  s.cf_re = cf2_rt2 * rt2_re

  -- dissipation function 2 CD / H*
  local di2, di2_s2, di2_u2, di2_t2, di2_d2, di2_ms, di2_re
  if ityp == 1 then
    local d, d_hk, d_rt = dil(hk2, rt2)
    di2 = d
    di2_u2 = d_hk * hk2_u2 + d_rt * rt2_u2
    di2_t2 = d_hk * hk2_t2 + d_rt * rt2_t2
    di2_d2 = d_hk * hk2_d2
    di2_s2 = 0.0
    di2_ms = d_hk * hk2_ms + d_rt * rt2_ms
    di2_re = d_rt * rt2_re
  elseif ityp == 2 then
    -- turbulent wall contribution
    local cf2t, cf2t_hk2, cf2t_rt2, cf2t_m2 = cft(hk2, rt2, m2)
    local cf2t_u2 = cf2t_hk2 * hk2_u2 + cf2t_rt2 * rt2_u2 + cf2t_m2 * m2_u2
    local cf2t_t2 = cf2t_hk2 * hk2_t2 + cf2t_rt2 * rt2_t2
    local cf2t_d2 = cf2t_hk2 * hk2_d2
    local cf2t_ms = cf2t_hk2 * hk2_ms + cf2t_rt2 * rt2_ms + cf2t_m2 * m2_ms
    local cf2t_re = cf2t_rt2 * rt2_re
    di2 = (0.5 * cf2t * us2) * 2.0 / hs2
    local di2_hs2 = -(0.5 * cf2t * us2) * 2.0 / (hs2 * hs2)
    local di2_us2 = (0.5 * cf2t) * 2.0 / hs2
    local di2_cf2t = (0.5 * us2) * 2.0 / hs2
    di2_s2 = 0.0
    di2_u2 = di2_hs2 * hs2_u2 + di2_us2 * us2_u2 + di2_cf2t * cf2t_u2
    di2_t2 = di2_hs2 * hs2_t2 + di2_us2 * us2_t2 + di2_cf2t * cf2t_t2
    di2_d2 = di2_hs2 * hs2_d2 + di2_us2 * us2_d2 + di2_cf2t * cf2t_d2
    di2_ms = di2_hs2 * hs2_ms + di2_us2 * us2_ms + di2_cf2t * cf2t_ms
    di2_re = di2_hs2 * hs2_re + di2_us2 * us2_re + di2_cf2t * cf2t_re
    -- minimum Hk for the wake layer to still exist
    local grt = log(rt2)
    local hmin = 1.0 + 2.1 / grt
    local hm_rt2 = -(2.1 / (grt * grt)) / rt2
    -- factor correcting wall dissipation for very low Hk
    local fl = (hk2 - 1.0) / (hmin - 1.0)
    local fl_hk2 = 1.0 / (hmin - 1.0)
    local fl_rt2 = (-fl / (hmin - 1.0)) * hm_rt2
    local tfl = tanh(fl)
    local dfac = 0.5 + 0.5 * tfl
    local df_fl = 0.5 * (1.0 - tfl * tfl)
    local df_hk2 = df_fl * fl_hk2
    local df_rt2 = df_fl * fl_rt2
    di2_s2 = di2_s2 * dfac
    di2_u2 = di2_u2 * dfac + di2 * (df_hk2 * hk2_u2 + df_rt2 * rt2_u2)
    di2_t2 = di2_t2 * dfac + di2 * (df_hk2 * hk2_t2 + df_rt2 * rt2_t2)
    di2_d2 = di2_d2 * dfac + di2 * (df_hk2 * hk2_d2)
    di2_ms = di2_ms * dfac + di2 * (df_hk2 * hk2_ms + df_rt2 * rt2_ms)
    di2_re = di2_re * dfac + di2 * (df_rt2 * rt2_re)
    di2 = di2 * dfac
  else
    di2, di2_s2, di2_u2, di2_t2, di2_d2, di2_ms, di2_re = 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0
  end

  -- turbulent outer layer contribution
  if ityp ~= 1 then
    local s2 = s.s
    local dd = s2 * s2 * (0.995 - us2) * 2.0 / hs2
    local dd_hs2 = -s2 * s2 * (0.995 - us2) * 2.0 / (hs2 * hs2)
    local dd_us2 = -s2 * s2 * 2.0 / hs2
    local dd_s2 = s2 * 2.0 * (0.995 - us2) * 2.0 / hs2
    di2 = di2 + dd
    di2_s2 = dd_s2
    di2_u2 = di2_u2 + dd_hs2 * hs2_u2 + dd_us2 * us2_u2
    di2_t2 = di2_t2 + dd_hs2 * hs2_t2 + dd_us2 * us2_t2
    di2_d2 = di2_d2 + dd_hs2 * hs2_d2 + dd_us2 * us2_d2
    di2_ms = di2_ms + dd_hs2 * hs2_ms + dd_us2 * us2_ms
    di2_re = di2_re + dd_hs2 * hs2_re + dd_us2 * us2_re
    -- laminar stress contribution to outer layer CD
    dd = 0.15 * (0.995 - us2) * (0.995 - us2) / rt2 * 2.0 / hs2
    dd_us2 = -0.15 * (0.995 - us2) * 2.0 / rt2 * 2.0 / hs2
    dd_hs2 = -dd / hs2
    local dd_rt2 = -dd / rt2
    di2 = di2 + dd
    di2_u2 = di2_u2 + dd_hs2 * hs2_u2 + dd_us2 * us2_u2 + dd_rt2 * rt2_u2
    di2_t2 = di2_t2 + dd_hs2 * hs2_t2 + dd_us2 * us2_t2 + dd_rt2 * rt2_t2
    di2_d2 = di2_d2 + dd_hs2 * hs2_d2 + dd_us2 * us2_d2
    di2_ms = di2_ms + dd_hs2 * hs2_ms + dd_us2 * us2_ms + dd_rt2 * rt2_ms
    di2_re = di2_re + dd_hs2 * hs2_re + dd_us2 * us2_re + dd_rt2 * rt2_re
  end

  if ityp == 2 then
    local l, l_hk, l_rt = dil(hk2, rt2)
    if l > di2 then
      di2, di2_s2 = l, 0.0
      di2_u2 = l_hk * hk2_u2 + l_rt * rt2_u2
      di2_t2 = l_hk * hk2_t2 + l_rt * rt2_t2
      di2_d2 = l_hk * hk2_d2
      di2_ms = l_hk * hk2_ms + l_rt * rt2_ms
      di2_re = l_rt * rt2_re
    end
  end

  if ityp == 3 then
    -- laminar wake CD
    local l, l_hk, l_rt = dilw(hk2, rt2)
    if l > di2 then
      di2, di2_s2 = l, 0.0
      di2_u2 = l_hk * hk2_u2 + l_rt * rt2_u2
      di2_t2 = l_hk * hk2_t2 + l_rt * rt2_t2
      di2_d2 = l_hk * hk2_d2
      di2_ms = l_hk * hk2_ms + l_rt * rt2_ms
      di2_re = l_rt * rt2_re
    end
    -- double dissipation for the wake (two wake halves)
    di2, di2_s2, di2_u2, di2_t2 = di2 * 2.0, di2_s2 * 2.0, di2_u2 * 2.0, di2_t2 * 2.0
    di2_d2, di2_ms, di2_re = di2_d2 * 2.0, di2_ms * 2.0, di2_re * 2.0
  end
  s.di, s.di_s, s.di_u, s.di_t, s.di_d, s.di_ms, s.di_re =
    di2, di2_s2, di2_u2, di2_t2, di2_d2, di2_ms, di2_re

  -- BL thickness (Delta) from simplified Green's correlation
  local t2 = s.t
  local de2 = (3.15 + 1.72 / (hk2 - 1.0)) * t2 + s.d
  local de2_hk2 = (-1.72 / ((hk2 - 1.0) * (hk2 - 1.0))) * t2
  local de2_u2 = de2_hk2 * hk2_u2
  local de2_t2 = de2_hk2 * hk2_t2 + (3.15 + 1.72 / (hk2 - 1.0))
  local de2_d2 = de2_hk2 * hk2_d2 + 1.0
  local de2_ms = de2_hk2 * hk2_ms
  local HDMAX = 12.0
  if de2 > HDMAX * t2 then
    de2, de2_u2, de2_t2, de2_d2, de2_ms = HDMAX * t2, 0.0, HDMAX, 0.0, 0.0
  end
  s.de, s.de_u, s.de_t, s.de_d, s.de_ms = de2, de2_u2, de2_t2, de2_d2, de2_ms
end
M.blvar = blvar

-- The midpoint skin friction CFM (BLMID).
local function blmid(ityp)
  local a, b = S1, S2
  if M.simi then
    a.hk, a.hk_t, a.hk_d, a.hk_u, a.hk_ms = b.hk, b.hk_t, b.hk_d, b.hk_u, b.hk_ms
    a.rt, a.rt_t, a.rt_u, a.rt_ms, a.rt_re = b.rt, b.rt_t, b.rt_u, b.rt_ms, b.rt_re
    a.m, a.m_u, a.m_ms = b.m, b.m_u, b.m_ms
  end
  local hka = 0.5 * (a.hk + b.hk)
  local rta = 0.5 * (a.rt + b.rt)
  local ma = 0.5 * (a.m + b.m)
  local cfm_hka, cfm_rta, cfm_ma
  if ityp == 3 then
    CFM, cfm_hka, cfm_rta, cfm_ma = 0.0, 0.0, 0.0, 0.0
  elseif ityp == 1 then
    CFM, cfm_hka, cfm_rta, cfm_ma = cfl(hka, rta, ma)
  else
    CFM, cfm_hka, cfm_rta, cfm_ma = cft(hka, rta, ma)
    local l, l_hk, l_rt, l_m = cfl(hka, rta, ma)
    if l > CFM then CFM, cfm_hka, cfm_rta, cfm_ma = l, l_hk, l_rt, l_m end
  end
  CFM_U1 = 0.5 * (cfm_hka * a.hk_u + cfm_ma * a.m_u + cfm_rta * a.rt_u)
  CFM_T1 = 0.5 * (cfm_hka * a.hk_t + cfm_rta * a.rt_t)
  CFM_D1 = 0.5 * (cfm_hka * a.hk_d)
  CFM_U2 = 0.5 * (cfm_hka * b.hk_u + cfm_ma * b.m_u + cfm_rta * b.rt_u)
  CFM_T2 = 0.5 * (cfm_hka * b.hk_t + cfm_rta * b.rt_t)
  CFM_D2 = 0.5 * (cfm_hka * b.hk_d)
  CFM_MS = 0.5 * (cfm_hka * a.hk_ms + cfm_ma * a.m_ms + cfm_rta * a.rt_ms
                + cfm_hka * b.hk_ms + cfm_ma * b.m_ms + cfm_rta * b.rt_ms)
  CFM_RE = 0.5 * (cfm_rta * a.rt_re + cfm_rta * b.rt_re)
end
M.blmid = blmid

---------------------------------------------------------------------------------------------
-- transition

-- Checks for transition in the interval X1..X2 (TRCHEK2): solves the implicit amplification
-- equation for N2, and if transition occurs sets M.xt and its sensitivities. Sets M.tran,
-- M.trforc, M.trfree and S2.ampl. Returns a message if the N2 iteration did not converge.
function M.trchek()
  local DAEPS = 5.0e-5
  local a, b = S1, S2
  local amcrit, idampv, xiforc = M.amcrit, M.idampv, M.xiforc
  copy(b, C2SAV)
  local x1, t1, d1, u1, ampl1 = a.x, a.t, a.d, a.u, a.ampl
  local x2, t2, d2, u2 = b.x, b.t, b.d, b.u
  local hk1, rt1 = a.hk, a.rt

  local ax = axset(hk1, t1, rt1, ampl1, b.hk, t2, b.rt, b.ampl, amcrit, idampv)
  local ampl2 = ampl1 + ax * (x2 - x1)
  b.ampl = ampl2

  local warn
  local wf1, wf2, wf1_a1, wf2_a1, wf1_x1, wf2_x1, wf1_x2, wf2_x2, wf1_xf, wf2_xf
  local xt, tt, dt, ut, xt_a2, tt_a2, dt_a2, ut_a2, amplt, amplt_a2
  local hkt, hkt_tt, hkt_dt, hkt_ut, hkt_ms, rtt, rtt_tt, rtt_ut, rtt_ms, rtt_re
  local ax_hk1, ax_t1, ax_rt1, ax_a1, ax_hkt, ax_tt, ax_rtt, ax_at
  local converged = false
  for _ = 1, 30 do
    -- weighting factors for the "T" quantities from 1 and 2
    local sfa, sfa_a1, sfa_a2
    if ampl2 <= amcrit then
      amplt, amplt_a2 = ampl2, 1.0
      sfa, sfa_a1, sfa_a2 = 1.0, 0.0, 0.0
    else
      amplt, amplt_a2 = amcrit, 0.0
      sfa = (amplt - ampl1) / (ampl2 - ampl1)
      sfa_a1 = (sfa - 1.0) / (ampl2 - ampl1)
      sfa_a2 = (-sfa) / (ampl2 - ampl1)
    end
    local sfx, sfx_x1, sfx_x2, sfx_xf
    if xiforc < x2 then
      sfx = (xiforc - x1) / (x2 - x1)
      sfx_x1 = (sfx - 1.0) / (x2 - x1)
      sfx_x2 = (-sfx) / (x2 - x1)
      sfx_xf = 1.0 / (x2 - x1)
    else
      sfx, sfx_x1, sfx_x2, sfx_xf = 1.0, 0.0, 0.0, 0.0
    end
    local wf2_a2
    if sfa < sfx then
      wf2, wf2_a1, wf2_a2, wf2_x1, wf2_x2, wf2_xf = sfa, sfa_a1, sfa_a2, 0.0, 0.0, 0.0
    else
      wf2, wf2_a1, wf2_a2, wf2_x1, wf2_x2, wf2_xf = sfx, 0.0, 0.0, sfx_x1, sfx_x2, sfx_xf
    end
    wf1 = 1.0 - wf2
    wf1_a1, wf1_x1, wf1_x2, wf1_xf = -wf2_a1, -wf2_x1, -wf2_x2, -wf2_xf
    local wf1_a2 = -wf2_a2

    -- BL variables at XT
    xt = x1 * wf1 + x2 * wf2
    tt = t1 * wf1 + t2 * wf2
    dt = d1 * wf1 + d2 * wf2
    ut = u1 * wf1 + u2 * wf2
    xt_a2 = x1 * wf1_a2 + x2 * wf2_a2
    tt_a2 = t1 * wf1_a2 + t2 * wf2_a2
    dt_a2 = d1 * wf1_a2 + d2 * wf2_a2
    ut_a2 = u1 * wf1_a2 + u2 * wf2_a2

    -- laminar secondary "T" variables, temporarily in the "2" variables
    b.x, b.t, b.d, b.u = xt, tt, dt, ut
    blkin()
    hkt, hkt_tt, hkt_dt, hkt_ut, hkt_ms = b.hk, b.hk_t, b.hk_d, b.hk_u, b.hk_ms
    rtt, rtt_tt, rtt_ut, rtt_ms, rtt_re = b.rt, b.rt_t, b.rt_u, b.rt_ms, b.rt_re
    copy(C2SAV, b)
    b.ampl = ampl2

    -- amplification rate over X1..XT
    local ax_a2
    -- (into new locals and then in threes: the parser nests once per target of an assignment,
    -- and SOS allows it 20 levels in all)
    local r1, r2, r3, r4, r5, r6, r7, r8, r9 =
      axset(hk1, t1, rt1, ampl1, hkt, tt, rtt, amplt, amcrit, idampv)
    ax, ax_hk1, ax_t1 = r1, r2, r3
    ax_rt1, ax_a1, ax_hkt = r4, r5, r6
    ax_tt, ax_rtt, ax_at = r7, r8, r9
    if ax <= 0.0 then converged = true break end

    ax_a2 = (ax_hkt * hkt_tt + ax_tt + ax_rtt * rtt_tt) * tt_a2
          + (ax_hkt * hkt_dt) * dt_a2
          + (ax_hkt * hkt_ut + ax_rtt * rtt_ut) * ut_a2
          + ax_at * amplt_a2

    -- residual for the implicit AMPL2 definition
    local res = ampl2 - ampl1 - ax * (x2 - x1)
    local res_a2 = 1.0 - ax_a2 * (x2 - x1)
    local da2 = -res / res_a2
    local rlx = 1.0
    local dxt = xt_a2 * da2
    if rlx * abs(dxt / (x2 - x1)) > 0.05 then rlx = 0.05 * abs((x2 - x1) / dxt) end
    if rlx * abs(da2) > 1.0 then rlx = 1.0 * abs(1.0 / da2) end
    if abs(da2) < DAEPS then converged = true break end
    if (ampl2 > amcrit and ampl2 + rlx * da2 < amcrit)
        or (ampl2 < amcrit and ampl2 + rlx * da2 > amcrit) then
      ampl2 = amcrit
    else
      ampl2 = ampl2 + rlx * da2
    end
    b.ampl = ampl2
  end
  if not converged then
    warn = ("TRCHEK2: N2 convergence failed (x %.5f %.5f %.5f, N %.3f %.3f %.3f)"):format(
      x1, xt, x2, ampl1, amplt, ampl2)
  end

  -- free or forced transition?
  local trfree = ampl2 >= amcrit
  local trforc = xiforc > x1 and xiforc <= x2
  M.tran = trforc or trfree
  M.trforc, M.trfree = trforc, trfree
  if not M.tran then return warn end
  if trfree and trforc then
    trforc = xiforc < xt
    trfree = xiforc >= xt
    M.trforc, M.trfree = trforc, trfree
  end

  if trforc then
    M.xt = xiforc
    M.xt_a1, M.xt_x1, M.xt_t1, M.xt_d1, M.xt_u1 = 0.0, 0.0, 0.0, 0.0, 0.0
    M.xt_x2, M.xt_t2, M.xt_d2, M.xt_u2 = 0.0, 0.0, 0.0, 0.0
    M.xt_ms, M.xt_re, M.xt_xf = 0.0, 0.0, 1.0
    return warn
  end

  -- free transition: sensitivities of XT
  M.xt = xt
  local xt_x1, tt_t1, dt_d1, ut_u1 = wf1, wf1, wf1, wf1
  local xt_x2, tt_t2, dt_d2, ut_u2 = wf2, wf2, wf2, wf2
  local xt_a1 = x1 * wf1_a1 + x2 * wf2_a1
  local tt_a1 = t1 * wf1_a1 + t2 * wf2_a1
  local dt_a1 = d1 * wf1_a1 + d2 * wf2_a1
  local ut_a1 = u1 * wf1_a1 + u2 * wf2_a1
  xt_x1 = x1 * wf1_x1 + x2 * wf2_x1 + xt_x1
  local tt_x1 = t1 * wf1_x1 + t2 * wf2_x1
  local dt_x1 = d1 * wf1_x1 + d2 * wf2_x1
  local ut_x1 = u1 * wf1_x1 + u2 * wf2_x1
  xt_x2 = x1 * wf1_x2 + x2 * wf2_x2 + xt_x2
  local tt_x2 = t1 * wf1_x2 + t2 * wf2_x2
  local dt_x2 = d1 * wf1_x2 + d2 * wf2_x2
  local ut_x2 = u1 * wf1_x2 + u2 * wf2_x2
  local tt_xf = t1 * wf1_xf + t2 * wf2_xf
  local dt_xf = d1 * wf1_xf + d2 * wf2_xf
  local ut_xf = u1 * wf1_xf + u2 * wf2_xf

  local axt_t = ax_hkt * hkt_tt + ax_tt + ax_rtt * rtt_tt
  local axt_d = ax_hkt * hkt_dt
  local axt_u = ax_hkt * hkt_ut + ax_rtt * rtt_ut
  local ax_T1 = ax_hk1 * a.hk_t + ax_t1 + ax_rt1 * a.rt_t + axt_t * tt_t1
  local ax_D1 = ax_hk1 * a.hk_d + axt_d * dt_d1
  local ax_U1 = ax_hk1 * a.hk_u + ax_rt1 * a.rt_u + axt_u * ut_u1
  local ax_A1 = ax_a1 + axt_t * tt_a1 + axt_d * dt_a1 + axt_u * ut_a1
  local ax_X1 = axt_t * tt_x1 + axt_d * dt_x1 + axt_u * ut_x1
  local ax_T2 = axt_t * tt_t2
  local ax_D2 = axt_d * dt_d2
  local ax_U2 = axt_u * ut_u2
  local ax_A2 = ax_at * amplt_a2 + axt_t * tt_a2 + axt_d * dt_a2 + axt_u * ut_a2
  local ax_X2 = axt_t * tt_x2 + axt_d * dt_x2 + axt_u * ut_x2
  local ax_XF = axt_t * tt_xf + axt_d * dt_xf + axt_u * ut_xf
  local ax_MS = ax_hkt * hkt_ms + ax_rtt * rtt_ms + ax_hk1 * a.hk_ms + ax_rt1 * a.rt_ms
  local ax_RE = ax_rtt * rtt_re + ax_rt1 * a.rt_re

  -- sensitivities of the residual RES = AMPL2 - AMPL1 - AX*(X2-X1)
  local z_ax = -(x2 - x1)
  local z_a1 = z_ax * ax_A1 - 1.0
  local z_t1 = z_ax * ax_T1
  local z_d1 = z_ax * ax_D1
  local z_u1 = z_ax * ax_U1
  local z_x1 = z_ax * ax_X1 + ax
  local z_a2 = z_ax * ax_A2 + 1.0
  local z_t2 = z_ax * ax_T2
  local z_d2 = z_ax * ax_D2
  local z_u2 = z_ax * ax_U2
  local z_x2 = z_ax * ax_X2 - ax
  local z_ms = z_ax * ax_MS
  local z_re = z_ax * ax_RE
  local _ = ax_XF

  -- sensitivities of XT, with RES stationary for the A2 constraint
  local r = xt_a2 / z_a2
  M.xt_a1 = xt_a1 - r * z_a1
  M.xt_t1 = -r * z_t1
  M.xt_d1 = -r * z_d1
  M.xt_u1 = -r * z_u1
  M.xt_x1 = xt_x1 - r * z_x1
  M.xt_t2 = -r * z_t2
  M.xt_d2 = -r * z_d2
  M.xt_u2 = -r * z_u2
  M.xt_x2 = xt_x2 - r * z_x2
  M.xt_ms = -r * z_ms
  M.xt_re = -r * z_re
  M.xt_xf = 0.0
  return warn
end

---------------------------------------------------------------------------------------------
-- the interval equations

local function zero_sys()
  for k = 1, 4 do
    VSREZ[k], VSM[k], VSR[k], VSX[k] = 0.0, 0.0, 0.0, 0.0
    local r1, r2 = VS1[k], VS2[k]
    for l = 1, 5 do r1[l] = 0.0; r2[l] = 0.0 end
  end
end

-- The Newton system coefficients and residuals for the interval (BLDIF). ityp: 0 similarity
-- station, 1 laminar, 2 turbulent, 3 wake.
local function bldif(ityp)
  local a, b = S1, S2
  local x1, x2, u1, u2, t1, t2 = a.x, b.x, a.u, b.u, a.t, b.t
  local xlog, ulog, tlog, hlog, ddlog
  if ityp == 0 then
    xlog, ulog = 1.0, M.bule
    tlog = 0.5 * (1.0 - M.bule)
    hlog, ddlog = 0.0, 0.0
  else
    xlog = log(x2 / x1)
    ulog = log(u2 / u1)
    tlog = log(t2 / t1)
    hlog = log(b.hs / a.hs)
    ddlog = 1.0
  end
  zero_sys()

  -- local upwinding, based on the local change in log(Hk-1)
  local hk1, hk2 = a.hk, b.hk
  local HUPWT = 1.0
  local hdcon = 5.0 * HUPWT / (hk2 * hk2)
  local hd_hk1 = 0.0
  local hd_hk2 = -hdcon * 2.0 / hk2
  if ityp == 3 then
    hdcon = HUPWT / (hk2 * hk2)
    hd_hk2 = -hdcon * 2.0 / hk2
  end
  local arg = abs((hk2 - 1.0) / (hk1 - 1.0))
  local hl = log(arg)
  local hl_hk1 = -1.0 / (hk1 - 1.0)
  local hl_hk2 = 1.0 / (hk2 - 1.0)
  local hlsq = min(hl * hl, 15.0)
  local ehh = exp(-hlsq * hdcon)
  local upw = 1.0 - 0.5 * ehh
  local upw_hl = ehh * hl * hdcon
  local upw_hd = 0.5 * ehh * hlsq
  local upw_hk1 = upw_hl * hl_hk1 + upw_hd * hd_hk1
  local upw_hk2 = upw_hl * hl_hk2 + upw_hd * hd_hk2
  local upw_u1 = upw_hk1 * a.hk_u
  local upw_t1 = upw_hk1 * a.hk_t
  local upw_d1 = upw_hk1 * a.hk_d
  local upw_u2 = upw_hk2 * b.hk_u
  local upw_t2 = upw_hk2 * b.hk_t
  local upw_d2 = upw_hk2 * b.hk_d
  local upw_ms = upw_hk1 * a.hk_ms + upw_hk2 * b.hk_ms

  local r1, r2 = VS1[1], VS2[1]
  if ityp == 0 then
    -- LE point: zero amplification
    r2[1] = 1.0
    VSR[1] = 0.0
    VSREZ[1] = -b.ampl
  elseif ityp == 1 then
    -- laminar: amplification equation
    local ax, ax_hk1, ax_t1, ax_rt1, ax_a1, ax_hk2, ax_t2, ax_rt2, ax_a2 =
      axset(hk1, t1, a.rt, a.ampl, hk2, t2, b.rt, b.ampl, M.amcrit, M.idampv)
    local rezc = b.ampl - a.ampl - ax * (x2 - x1)
    local z_ax = -(x2 - x1)
    r1[1] = z_ax * ax_a1 - 1.0
    r1[2] = z_ax * (ax_hk1 * a.hk_t + ax_t1 + ax_rt1 * a.rt_t)
    r1[3] = z_ax * (ax_hk1 * a.hk_d)
    r1[4] = z_ax * (ax_hk1 * a.hk_u + ax_rt1 * a.rt_u)
    r1[5] = ax
    r2[1] = z_ax * ax_a2 + 1.0
    r2[2] = z_ax * (ax_hk2 * b.hk_t + ax_t2 + ax_rt2 * b.rt_t)
    r2[3] = z_ax * (ax_hk2 * b.hk_d)
    r2[4] = z_ax * (ax_hk2 * b.hk_u + ax_rt2 * b.rt_u)
    r2[5] = -ax
    VSM[1] = z_ax * (ax_hk1 * a.hk_ms + ax_rt1 * a.rt_ms + ax_hk2 * b.hk_ms + ax_rt2 * b.rt_ms)
    VSR[1] = z_ax * (ax_rt1 * a.rt_re + ax_rt2 * b.rt_re)
    VSX[1] = 0.0
    VSREZ[1] = -rezc
  else
    -- turbulent: shear lag equation
    local s1, s2 = a.s, b.s
    local sa = (1.0 - upw) * s1 + upw * s2
    local cqa = (1.0 - upw) * a.cq + upw * b.cq
    local cfa = (1.0 - upw) * a.cf + upw * b.cf
    local hka = (1.0 - upw) * hk1 + upw * hk2
    local usa = 0.5 * (a.us + b.us)
    local rta = 0.5 * (a.rt + b.rt)
    local dea = 0.5 * (a.de + b.de)
    local da = 0.5 * (a.d + b.d)
    local ald = ityp == 3 and DLCON or 1.0

    -- equilibrium 1/Ue dUe/dx
    local hkc, hkc_hka, hkc_rta
    if ityp == 2 then
      hkc = hka - 1.0 - GCCON / rta
      hkc_hka = 1.0
      hkc_rta = GCCON / (rta * rta)
      if hkc < 0.01 then hkc, hkc_hka, hkc_rta = 0.01, 0.0, 0.0 end
    else
      hkc, hkc_hka, hkc_rta = hka - 1.0, 1.0, 0.0
    end
    local hr = hkc / (GACON * ald * hka)
    local hr_hka = hkc_hka / (GACON * ald * hka) - hr / hka
    local hr_rta = hkc_rta / (GACON * ald * hka)
    local uq = (0.5 * cfa - hr * hr) / (GBCON * da)
    local uq_hka = -2.0 * hr * hr_hka / (GBCON * da)
    local uq_rta = -2.0 * hr * hr_rta / (GBCON * da)
    local uq_cfa = 0.5 / (GBCON * da)
    local uq_da = -uq / da
    -- (XFOIL also linearizes UQ in each variable here, but uses only the parts above)

    local scc = SCCON * 1.333 / (1.0 + usa)
    local scc_usa = -scc / (1.0 + usa)
    local slog = log(s2 / s1)
    local dxi = x2 - x1
    local rezc = scc * (cqa - sa * ald) * dxi - dea * 2.0 * slog + dea * 2.0 * (uq * dxi - ulog) * DUXCON

    local z_cfa = dea * 2.0 * uq_cfa * dxi * DUXCON
    local z_hka = dea * 2.0 * uq_hka * dxi * DUXCON
    local z_da = dea * 2.0 * uq_da * dxi * DUXCON
    local z_sl = -dea * 2.0
    local z_ul = -dea * 2.0 * DUXCON
    local z_dxi = scc * (cqa - sa * ald) + dea * 2.0 * uq * DUXCON
    local z_usa = scc_usa * (cqa - sa * ald) * dxi
    local z_cqa = scc * dxi
    local z_sa = -scc * dxi * ald
    local z_dea = 2.0 * ((uq * dxi - ulog) * DUXCON - slog)
    local z_upw = z_cqa * (b.cq - a.cq) + z_sa * (s2 - s1) + z_cfa * (b.cf - a.cf) + z_hka * (hk2 - hk1)
    local z_de1, z_de2 = 0.5 * z_dea, 0.5 * z_dea
    local z_us1, z_us2 = 0.5 * z_usa, 0.5 * z_usa
    local z_d1, z_d2 = 0.5 * z_da, 0.5 * z_da
    local z_u1 = -z_ul / u1
    local z_u2 = z_ul / u2
    local z_x1, z_x2 = -z_dxi, z_dxi
    local z_s1 = (1.0 - upw) * z_sa - z_sl / s1
    local z_s2 = upw * z_sa + z_sl / s2
    local z_cq1, z_cq2 = (1.0 - upw) * z_cqa, upw * z_cqa
    local z_cf1, z_cf2 = (1.0 - upw) * z_cfa, upw * z_cfa
    local z_hk1, z_hk2 = (1.0 - upw) * z_hka, upw * z_hka

    r1[1] = z_s1
    r1[2] = z_upw * upw_t1 + z_de1 * a.de_t + z_us1 * a.us_t
    r1[3] = z_d1 + z_upw * upw_d1 + z_de1 * a.de_d + z_us1 * a.us_d
    r1[4] = z_u1 + z_upw * upw_u1 + z_de1 * a.de_u + z_us1 * a.us_u
    r1[5] = z_x1
    r2[1] = z_s2
    r2[2] = z_upw * upw_t2 + z_de2 * b.de_t + z_us2 * b.us_t
    r2[3] = z_d2 + z_upw * upw_d2 + z_de2 * b.de_d + z_us2 * b.us_d
    r2[4] = z_u2 + z_upw * upw_u2 + z_de2 * b.de_u + z_us2 * b.us_u
    r2[5] = z_x2
    VSM[1] = z_upw * upw_ms + z_de1 * a.de_ms + z_us1 * a.us_ms + z_de2 * b.de_ms + z_us2 * b.us_ms

    r1[2] = r1[2] + z_cq1 * a.cq_t + z_cf1 * a.cf_t + z_hk1 * a.hk_t
    r1[3] = r1[3] + z_cq1 * a.cq_d + z_cf1 * a.cf_d + z_hk1 * a.hk_d
    r1[4] = r1[4] + z_cq1 * a.cq_u + z_cf1 * a.cf_u + z_hk1 * a.hk_u
    r2[2] = r2[2] + z_cq2 * b.cq_t + z_cf2 * b.cf_t + z_hk2 * b.hk_t
    r2[3] = r2[3] + z_cq2 * b.cq_d + z_cf2 * b.cf_d + z_hk2 * b.hk_d
    r2[4] = r2[4] + z_cq2 * b.cq_u + z_cf2 * b.cf_u + z_hk2 * b.hk_u
    VSM[1] = VSM[1] + z_cq1 * a.cq_ms + z_cf1 * a.cf_ms + z_hk1 * a.hk_ms
                    + z_cq2 * b.cq_ms + z_cf2 * b.cf_ms + z_hk2 * b.hk_ms
    VSR[1] = z_cq1 * a.cq_re + z_cf1 * a.cf_re + z_cq2 * b.cq_re + z_cf2 * b.cf_re
    VSX[1] = 0.0
    VSREZ[1] = -rezc
  end

  -- momentum equation
  local dw1, dw2 = a.dw, b.dw
  local ha = 0.5 * (a.h + b.h)
  local ma = 0.5 * (a.m + b.m)
  local xa = 0.5 * (x1 + x2)
  local ta = 0.5 * (t1 + t2)
  local hwa = 0.5 * (dw1 / t1 + dw2 / t2)
  local cf1, cf2 = a.cf, b.cf
  -- Cf term, using the central value CFM for better accuracy in drag
  local cfx = 0.50 * CFM * xa / ta + 0.25 * (cf1 * x1 / t1 + cf2 * x2 / t2)
  local cfx_xa = 0.50 * CFM / ta
  local cfx_ta = -0.50 * CFM * xa / (ta * ta)
  local cfx_x1 = 0.25 * cf1 / t1 + cfx_xa * 0.5
  local cfx_x2 = 0.25 * cf2 / t2 + cfx_xa * 0.5
  local cfx_t1 = -0.25 * cf1 * x1 / (t1 * t1) + cfx_ta * 0.5
  local cfx_t2 = -0.25 * cf2 * x2 / (t2 * t2) + cfx_ta * 0.5
  local cfx_cf1 = 0.25 * x1 / t1
  local cfx_cf2 = 0.25 * x2 / t2
  local cfx_cfm = 0.50 * xa / ta
  local btmp = ha + 2.0 - ma + hwa
  local rezt = tlog + btmp * ulog - xlog * 0.5 * cfx
  local z_cfx = -xlog * 0.5
  local z_ha = ulog
  local z_hwa = ulog
  local z_ma = -ulog
  local z_xl = -ddlog * 0.5 * cfx
  local z_ul = ddlog * btmp
  local z_tl = ddlog
  local z_cfm = z_cfx * cfx_cfm
  local z_cf1 = z_cfx * cfx_cf1
  local z_cf2 = z_cfx * cfx_cf2
  local z_t1 = -z_tl / t1 + z_cfx * cfx_t1 + z_hwa * 0.5 * (-dw1 / (t1 * t1))
  local z_t2 = z_tl / t2 + z_cfx * cfx_t2 + z_hwa * 0.5 * (-dw2 / (t2 * t2))
  local z_x1 = -z_xl / x1 + z_cfx * cfx_x1
  local z_x2 = z_xl / x2 + z_cfx * cfx_x2
  local z_u1 = -z_ul / u1
  local z_u2 = z_ul / u2
  r1, r2 = VS1[2], VS2[2]
  r1[2] = 0.5 * z_ha * a.h_t + z_cfm * CFM_T1 + z_cf1 * a.cf_t + z_t1
  r1[3] = 0.5 * z_ha * a.h_d + z_cfm * CFM_D1 + z_cf1 * a.cf_d
  r1[4] = 0.5 * z_ma * a.m_u + z_cfm * CFM_U1 + z_cf1 * a.cf_u + z_u1
  r1[5] = z_x1
  r2[2] = 0.5 * z_ha * b.h_t + z_cfm * CFM_T2 + z_cf2 * b.cf_t + z_t2
  r2[3] = 0.5 * z_ha * b.h_d + z_cfm * CFM_D2 + z_cf2 * b.cf_d
  r2[4] = 0.5 * z_ma * b.m_u + z_cfm * CFM_U2 + z_cf2 * b.cf_u + z_u2
  r2[5] = z_x2
  VSM[2] = 0.5 * z_ma * a.m_ms + z_cfm * CFM_MS + z_cf1 * a.cf_ms + 0.5 * z_ma * b.m_ms + z_cf2 * b.cf_ms
  VSR[2] = z_cfm * CFM_RE + z_cf1 * a.cf_re + z_cf2 * b.cf_re
  VSX[2] = 0.0
  VSREZ[2] = -rezt

  -- shape parameter equation
  local xot1, xot2 = x1 / t1, x2 / t2
  local hsa = 0.5 * (a.hs + b.hs)
  local hca = 0.5 * (a.hc + b.hc)
  local di1, di2 = a.di, b.di
  local dix = (1.0 - upw) * di1 * xot1 + upw * di2 * xot2
  cfx = (1.0 - upw) * cf1 * xot1 + upw * cf2 * xot2
  local dix_upw = di2 * xot2 - di1 * xot1
  local cfx_upw = cf2 * xot2 - cf1 * xot1
  btmp = 2.0 * hca / hsa + 1.0 - ha - hwa
  local rezh = hlog + btmp * ulog + xlog * (0.5 * cfx - dix)
  z_cfx = xlog * 0.5
  local z_dix = -xlog
  local z_hca = 2.0 * ulog / hsa
  z_ha = -ulog
  z_hwa = -ulog
  z_xl = ddlog * (0.5 * cfx - dix)
  z_ul = ddlog * btmp
  local z_hl = ddlog
  local z_upw = z_cfx * cfx_upw + z_dix * dix_upw
  local z_hs1 = -hca * ulog / (hsa * hsa) - z_hl / a.hs
  local z_hs2 = -hca * ulog / (hsa * hsa) + z_hl / b.hs
  z_cf1 = (1.0 - upw) * z_cfx * xot1
  z_cf2 = upw * z_cfx * xot2
  local z_di1 = (1.0 - upw) * z_dix * xot1
  local z_di2 = upw * z_dix * xot2
  z_t1 = (1.0 - upw) * (z_cfx * cf1 + z_dix * di1) * (-xot1 / t1)
  z_t2 = upw * (z_cfx * cf2 + z_dix * di2) * (-xot2 / t2)
  z_x1 = (1.0 - upw) * (z_cfx * cf1 + z_dix * di1) / t1 - z_xl / x1
  z_x2 = upw * (z_cfx * cf2 + z_dix * di2) / t2 + z_xl / x2
  z_u1 = -z_ul / u1
  z_u2 = z_ul / u2
  z_t1 = z_t1 + z_hwa * 0.5 * (-dw1 / (t1 * t1))
  z_t2 = z_t2 + z_hwa * 0.5 * (-dw2 / (t2 * t2))
  r1, r2 = VS1[3], VS2[3]
  r1[1] = z_di1 * a.di_s
  r1[2] = z_hs1 * a.hs_t + z_cf1 * a.cf_t + z_di1 * a.di_t + z_t1
  r1[3] = z_hs1 * a.hs_d + z_cf1 * a.cf_d + z_di1 * a.di_d
  r1[4] = z_hs1 * a.hs_u + z_cf1 * a.cf_u + z_di1 * a.di_u + z_u1
  r1[5] = z_x1
  r2[1] = z_di2 * b.di_s
  r2[2] = z_hs2 * b.hs_t + z_cf2 * b.cf_t + z_di2 * b.di_t + z_t2
  r2[3] = z_hs2 * b.hs_d + z_cf2 * b.cf_d + z_di2 * b.di_d
  r2[4] = z_hs2 * b.hs_u + z_cf2 * b.cf_u + z_di2 * b.di_u + z_u2
  r2[5] = z_x2
  VSM[3] = z_hs1 * a.hs_ms + z_cf1 * a.cf_ms + z_di1 * a.di_ms + z_hs2 * b.hs_ms + z_cf2 * b.cf_ms + z_di2 * b.di_ms
  VSR[3] = z_hs1 * a.hs_re + z_cf1 * a.cf_re + z_di1 * a.di_re + z_hs2 * b.hs_re + z_cf2 * b.cf_re + z_di2 * b.di_re
  r1[2] = r1[2] + 0.5 * (z_hca * a.hc_t + z_ha * a.h_t) + z_upw * upw_t1
  r1[3] = r1[3] + 0.5 * (z_hca * a.hc_d + z_ha * a.h_d) + z_upw * upw_d1
  r1[4] = r1[4] + 0.5 * (z_hca * a.hc_u) + z_upw * upw_u1
  r2[2] = r2[2] + 0.5 * (z_hca * b.hc_t + z_ha * b.h_t) + z_upw * upw_t2
  r2[3] = r2[3] + 0.5 * (z_hca * b.hc_d + z_ha * b.h_d) + z_upw * upw_d2
  r2[4] = r2[4] + 0.5 * (z_hca * b.hc_u) + z_upw * upw_u2
  VSM[3] = VSM[3] + 0.5 * (z_hca * a.hc_ms) + z_upw * upw_ms + 0.5 * (z_hca * b.hc_ms)
  VSX[3] = 0.0
  VSREZ[3] = -rezh
end

-- The Newton system for a transition interval (TRDIF): the laminar part X1..XT and the
-- turbulent part XT..X2, summed.
local BL1, BL2, BT1, BT2 = block(), block(), block(), block()
local BLREZ, BLM, BLR, BLX = {}, {}, {}, {}
local BTREZ, BTM, BTR, BTX = {}, {}, {}, {}

local function trdif()
  local a, b = S1, S2
  copy(a, C1SAV)
  copy(b, C2SAV)
  local x1, x2, t1, t2, d1, d2, u1, u2 = a.x, b.x, a.t, b.t, a.d, b.d, a.u, b.u
  local xt = M.xt
  local xt_a1, xt_x1, xt_x2, xt_t1, xt_t2 = M.xt_a1, M.xt_x1, M.xt_x2, M.xt_t1, M.xt_t2
  local xt_d1, xt_d2, xt_u1, xt_u2 = M.xt_d1, M.xt_d2, M.xt_u1, M.xt_u2
  local xt_ms, xt_re, xt_xf = M.xt_ms, M.xt_re, M.xt_xf

  -- weighting factors for linear interpolation to the transition point
  local wf2 = (xt - x1) / (x2 - x1)
  local wf2_xt = 1.0 / (x2 - x1)
  local wf2_a1 = wf2_xt * xt_a1
  local wf2_x1 = wf2_xt * xt_x1 + (wf2 - 1.0) / (x2 - x1)
  local wf2_x2 = wf2_xt * xt_x2 - wf2 / (x2 - x1)
  local wf2_t1 = wf2_xt * xt_t1
  local wf2_t2 = wf2_xt * xt_t2
  local wf2_d1 = wf2_xt * xt_d1
  local wf2_d2 = wf2_xt * xt_d2
  local wf2_u1 = wf2_xt * xt_u1
  local wf2_u2 = wf2_xt * xt_u2
  local wf2_ms = wf2_xt * xt_ms
  local wf2_re = wf2_xt * xt_re
  local wf2_xf = wf2_xt * xt_xf
  local wf1 = 1.0 - wf2
  local wf1_a1, wf1_x1, wf1_x2, wf1_t1, wf1_t2 = -wf2_a1, -wf2_x1, -wf2_x2, -wf2_t1, -wf2_t2
  local wf1_d1, wf1_d2, wf1_u1, wf1_u2 = -wf2_d1, -wf2_d2, -wf2_u1, -wf2_u2
  local wf1_ms, wf1_re, wf1_xf = -wf2_ms, -wf2_re, -wf2_xf

  -- laminar part, X1..XT: primary variables at the transition point
  local tt = t1 * wf1 + t2 * wf2
  local tt_a1 = t1 * wf1_a1 + t2 * wf2_a1
  local tt_x1 = t1 * wf1_x1 + t2 * wf2_x1
  local tt_x2 = t1 * wf1_x2 + t2 * wf2_x2
  local tt_t1 = t1 * wf1_t1 + t2 * wf2_t1 + wf1
  local tt_t2 = t1 * wf1_t2 + t2 * wf2_t2 + wf2
  local tt_d1 = t1 * wf1_d1 + t2 * wf2_d1
  local tt_d2 = t1 * wf1_d2 + t2 * wf2_d2
  local tt_u1 = t1 * wf1_u1 + t2 * wf2_u1
  local tt_u2 = t1 * wf1_u2 + t2 * wf2_u2
  local tt_ms = t1 * wf1_ms + t2 * wf2_ms
  local tt_re = t1 * wf1_re + t2 * wf2_re
  local tt_xf = t1 * wf1_xf + t2 * wf2_xf

  local dt = d1 * wf1 + d2 * wf2
  local dt_a1 = d1 * wf1_a1 + d2 * wf2_a1
  local dt_x1 = d1 * wf1_x1 + d2 * wf2_x1
  local dt_x2 = d1 * wf1_x2 + d2 * wf2_x2
  local dt_t1 = d1 * wf1_t1 + d2 * wf2_t1
  local dt_t2 = d1 * wf1_t2 + d2 * wf2_t2
  local dt_d1 = d1 * wf1_d1 + d2 * wf2_d1 + wf1
  local dt_d2 = d1 * wf1_d2 + d2 * wf2_d2 + wf2
  local dt_u1 = d1 * wf1_u1 + d2 * wf2_u1
  local dt_u2 = d1 * wf1_u2 + d2 * wf2_u2
  local dt_ms = d1 * wf1_ms + d2 * wf2_ms
  local dt_re = d1 * wf1_re + d2 * wf2_re
  local dt_xf = d1 * wf1_xf + d2 * wf2_xf

  local ut = u1 * wf1 + u2 * wf2
  local ut_a1 = u1 * wf1_a1 + u2 * wf2_a1
  local ut_x1 = u1 * wf1_x1 + u2 * wf2_x1
  local ut_x2 = u1 * wf1_x2 + u2 * wf2_x2
  local ut_t1 = u1 * wf1_t1 + u2 * wf2_t1
  local ut_t2 = u1 * wf1_t2 + u2 * wf2_t2
  local ut_d1 = u1 * wf1_d1 + u2 * wf2_d1
  local ut_d2 = u1 * wf1_d2 + u2 * wf2_d2
  local ut_u1 = u1 * wf1_u1 + u2 * wf2_u1 + wf1
  local ut_u2 = u1 * wf1_u2 + u2 * wf2_u2 + wf2
  local ut_ms = u1 * wf1_ms + u2 * wf2_ms
  local ut_re = u1 * wf1_re + u2 * wf2_re
  local ut_xf = u1 * wf1_xf + u2 * wf2_xf

  -- "T" variables at XT, in the "2" variables
  b.x, b.t, b.d, b.u = xt, tt, dt, ut
  b.ampl = M.amcrit
  b.s = 0.0
  blkin()
  blvar(1)
  blmid(1)
  bldif(1)

  -- convert the sensitivities wrt the "T" variables into ones wrt "1" and "2"
  for k = 2, 3 do
    local v1, v2, l1, l2 = VS1[k], VS2[k], BL1[k], BL2[k]
    BLREZ[k] = VSREZ[k]
    BLM[k] = VSM[k] + v2[2] * tt_ms + v2[3] * dt_ms + v2[4] * ut_ms + v2[5] * xt_ms
    BLR[k] = VSR[k] + v2[2] * tt_re + v2[3] * dt_re + v2[4] * ut_re + v2[5] * xt_re
    BLX[k] = VSX[k] + v2[2] * tt_xf + v2[3] * dt_xf + v2[4] * ut_xf + v2[5] * xt_xf
    l1[1] = v1[1] + v2[2] * tt_a1 + v2[3] * dt_a1 + v2[4] * ut_a1 + v2[5] * xt_a1
    l1[2] = v1[2] + v2[2] * tt_t1 + v2[3] * dt_t1 + v2[4] * ut_t1 + v2[5] * xt_t1
    l1[3] = v1[3] + v2[2] * tt_d1 + v2[3] * dt_d1 + v2[4] * ut_d1 + v2[5] * xt_d1
    l1[4] = v1[4] + v2[2] * tt_u1 + v2[3] * dt_u1 + v2[4] * ut_u1 + v2[5] * xt_u1
    l1[5] = v1[5] + v2[2] * tt_x1 + v2[3] * dt_x1 + v2[4] * ut_x1 + v2[5] * xt_x1
    l2[1] = 0.0
    l2[2] = v2[2] * tt_t2 + v2[3] * dt_t2 + v2[4] * ut_t2 + v2[5] * xt_t2
    l2[3] = v2[2] * tt_d2 + v2[3] * dt_d2 + v2[4] * ut_d2 + v2[5] * xt_d2
    l2[4] = v2[2] * tt_u2 + v2[3] * dt_u2 + v2[4] * ut_u2 + v2[5] * xt_u2
    l2[5] = v2[2] * tt_x2 + v2[3] * dt_x2 + v2[4] * ut_x2 + v2[5] * xt_x2
  end

  -- turbulent part, XT..X2: the equilibrium shear coefficient at the transition point
  blvar(2)
  local hk2 = b.hk
  local ctr = CTRCON * exp(-CTRCEX / (hk2 - 1.0))
  local ctr_hk2 = ctr * CTRCEX / ((hk2 - 1.0) * (hk2 - 1.0))
  local cq2 = b.cq
  local st = ctr * cq2
  local st_tt = ctr * b.cq_t + cq2 * ctr_hk2 * b.hk_t
  local st_dt = ctr * b.cq_d + cq2 * ctr_hk2 * b.hk_d
  local st_ut = ctr * b.cq_u + cq2 * ctr_hk2 * b.hk_u
  local st_ms = ctr * b.cq_ms + cq2 * ctr_hk2 * b.hk_ms
  local st_re = ctr * b.cq_re
  local st_a1 = st_tt * tt_a1 + st_dt * dt_a1 + st_ut * ut_a1
  local st_x1 = st_tt * tt_x1 + st_dt * dt_x1 + st_ut * ut_x1
  local st_x2 = st_tt * tt_x2 + st_dt * dt_x2 + st_ut * ut_x2
  local st_t1 = st_tt * tt_t1 + st_dt * dt_t1 + st_ut * ut_t1
  local st_t2 = st_tt * tt_t2 + st_dt * dt_t2 + st_ut * ut_t2
  local st_d1 = st_tt * tt_d1 + st_dt * dt_d1 + st_ut * ut_d1
  local st_d2 = st_tt * tt_d2 + st_dt * dt_d2 + st_ut * ut_d2
  local st_u1 = st_tt * tt_u1 + st_dt * dt_u1 + st_ut * ut_u1
  local st_u2 = st_tt * tt_u2 + st_dt * dt_u2 + st_ut * ut_u2
  st_ms = st_tt * tt_ms + st_dt * dt_ms + st_ut * ut_ms + st_ms
  st_re = st_tt * tt_re + st_dt * dt_re + st_ut * ut_re + st_re
  local st_xf = st_tt * tt_xf + st_dt * dt_xf + st_ut * ut_xf

  b.ampl = 0.0
  b.s = st
  blvar(2)
  -- "1" variables to the "T" ones, "2" back to the saved turbulent ones
  copy(b, a)
  copy(C2SAV, b)
  blmid(2)
  bldif(2)

  for k = 1, 3 do
    local v1, v2, t1r, t2r = VS1[k], VS2[k], BT1[k], BT2[k]
    BTREZ[k] = VSREZ[k]
    BTM[k] = VSM[k] + v1[1] * st_ms + v1[2] * tt_ms + v1[3] * dt_ms + v1[4] * ut_ms + v1[5] * xt_ms
    BTR[k] = VSR[k] + v1[1] * st_re + v1[2] * tt_re + v1[3] * dt_re + v1[4] * ut_re + v1[5] * xt_re
    BTX[k] = VSX[k] + v1[1] * st_xf + v1[2] * tt_xf + v1[3] * dt_xf + v1[4] * ut_xf + v1[5] * xt_xf
    t1r[1] = v1[1] * st_a1 + v1[2] * tt_a1 + v1[3] * dt_a1 + v1[4] * ut_a1 + v1[5] * xt_a1
    t1r[2] = v1[1] * st_t1 + v1[2] * tt_t1 + v1[3] * dt_t1 + v1[4] * ut_t1 + v1[5] * xt_t1
    t1r[3] = v1[1] * st_d1 + v1[2] * tt_d1 + v1[3] * dt_d1 + v1[4] * ut_d1 + v1[5] * xt_d1
    t1r[4] = v1[1] * st_u1 + v1[2] * tt_u1 + v1[3] * dt_u1 + v1[4] * ut_u1 + v1[5] * xt_u1
    t1r[5] = v1[1] * st_x1 + v1[2] * tt_x1 + v1[3] * dt_x1 + v1[4] * ut_x1 + v1[5] * xt_x1
    t2r[1] = v2[1]
    t2r[2] = v2[2] + v1[1] * st_t2 + v1[2] * tt_t2 + v1[3] * dt_t2 + v1[4] * ut_t2 + v1[5] * xt_t2
    t2r[3] = v2[3] + v1[1] * st_d2 + v1[2] * tt_d2 + v1[3] * dt_d2 + v1[4] * ut_d2 + v1[5] * xt_d2
    t2r[4] = v2[4] + v1[1] * st_u2 + v1[2] * tt_u2 + v1[3] * dt_u2 + v1[4] * ut_u2 + v1[5] * xt_u2
    t2r[5] = v2[5] + v1[1] * st_x2 + v1[2] * tt_x2 + v1[3] * dt_x2 + v1[4] * ut_x2 + v1[5] * xt_x2
  end

  -- add up the laminar and turbulent parts
  VSREZ[1], VSM[1], VSR[1], VSX[1] = BTREZ[1], BTM[1], BTR[1], BTX[1]
  for k = 2, 3 do
    VSREZ[k] = BLREZ[k] + BTREZ[k]
    VSM[k] = BLM[k] + BTM[k]
    VSR[k] = BLR[k] + BTR[k]
    VSX[k] = BLX[k] + BTX[k]
  end
  for l = 1, 5 do
    VS1[1][l] = BT1[1][l]
    VS2[1][l] = BT2[1][l]
    VS1[2][l] = BL1[2][l] + BT1[2][l]
    VS2[2][l] = BL2[2][l] + BT2[2][l]
    VS1[3][l] = BL1[3][l] + BT1[3][l]
    VS2[3][l] = BL2[3][l] + BT2[3][l]
  end
  copy(C1SAV, a)
end

-- The Newton system for the current interval (BLSYS), in terms of the incompressible Ue.
function M.blsys()
  if M.wake then
    blvar(3); blmid(3)
  elseif M.turb or M.tran then
    blvar(2); blmid(2)
  else
    blvar(1); blmid(1)
  end
  if M.simi then copy(S2, S1) end
  if M.tran then
    trdif()
  elseif M.simi then
    bldif(0)
  elseif not M.turb then
    bldif(1)
  elseif M.wake then
    bldif(3)
  else
    bldif(2)
  end
  if M.simi then
    -- at the similarity station "1" variables are really "2" variables
    for k = 1, 4 do
      local r1, r2 = VS1[k], VS2[k]
      for l = 1, 5 do r2[l] = r1[l] + r2[l]; r1[l] = 0.0 end
    end
  end
  -- to incompressible Uei and Mach
  local a, b = S1, S2
  for k = 1, 4 do
    local res_u1, res_u2, res_ms = VS1[k][4], VS2[k][4], VSM[k]
    VS1[k][4] = res_u1 * a.u_uei
    VS2[k][4] = res_u2 * b.u_uei
    VSM[k] = res_u1 * a.u_ms + res_u2 * b.u_ms + res_ms
  end
end

-- The "dummy" system between the airfoil TE and the first wake point just behind it (TESYS).
function M.tesys(cte, tte, dte)
  zero_sys()
  blvar(3)
  local b = S2
  VS1[1][1], VS2[1][1], VSREZ[1] = -1.0, 1.0, cte - b.s
  VS1[2][2], VS2[2][2], VSREZ[2] = -1.0, 1.0, tte - b.t
  VS1[3][3], VS2[3][3], VSREZ[3] = -1.0, 1.0, dte - b.d - b.dw
end

-- Solves the n by n system z (rows of tables) with right side r in place (GAUSS).
function M.gauss(n, z, r)
  for np = 1, n - 1 do
    local np1 = np + 1
    local nx = np
    for k = np1, n do
      if abs(z[k][np]) - abs(z[nx][np]) > 0.0 then nx = k end
    end
    local zp, zx = z[np], z[nx]
    local pivot = 1.0 / zx[np]
    zx[np] = zp[np]
    for l = np1, n do
      local temp = zx[l] * pivot
      zx[l] = zp[l]
      zp[l] = temp
    end
    local temp = r[nx] * pivot
    r[nx] = r[np]
    r[np] = temp
    for k = np1, n do
      local zk = z[k]
      local ztmp = zk[np]
      for l = np1, n do zk[l] = zk[l] - ztmp * zp[l] end
      r[k] = r[k] - ztmp * r[np]
    end
  end
  r[n] = r[n] / z[n][n]
  for np = n - 1, 1, -1 do
    local zp = z[np]
    for k = np + 1, n do r[np] = r[np] - zp[k] * r[k] end
  end
end

return M
