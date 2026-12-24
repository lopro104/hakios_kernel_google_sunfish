; bits_fs: a fragment function that holds operations on bits against answers worked out beside them, and gives the share that
; is right, 1 1 1 1: bit counts and reversals of 32, 16 and 8 bits, of zero too; saturation, abs and funnel shifts; rgb10a2 and
; rgb9e5; the last always. air_run bits_fs.bc prints it (the inputs are constants: NIR's own evaluator answers).
; Written by a script, ours, MIT: only the SHAPE of the metadata is Apple's convention.

source_filename = "bits_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

declare i32 @llvm.ctpop.i32(i32)
declare i32 @llvm.ctlz.i32(i32, i1)
declare i32 @llvm.cttz.i32(i32, i1)
declare i32 @air.popcount.i32(i32)
declare i32 @air.clz.i32(i32)
declare i32 @air.ctz.i32(i32)
declare i32 @llvm.bitreverse.i32(i32)
declare i32 @air.reverse_bits.i32(i32)
declare i32 @llvm.bswap.i32(i32)
declare i16 @llvm.ctpop.i16(i16)
declare i16 @llvm.ctlz.i16(i16, i1)
declare i16 @llvm.cttz.i16(i16, i1)
declare i16 @air.popcount.i16(i16)
declare i16 @air.clz.i16(i16)
declare i16 @air.ctz.i16(i16)
declare i16 @llvm.bitreverse.i16(i16)
declare i16 @air.reverse_bits.i16(i16)
declare i16 @llvm.bswap.i16(i16)
declare i8 @llvm.ctpop.i8(i8)
declare i8 @llvm.ctlz.i8(i8, i1)
declare i8 @llvm.cttz.i8(i8, i1)
declare i8 @air.popcount.i8(i8)
declare i8 @air.clz.i8(i8)
declare i8 @air.ctz.i8(i8)
declare i8 @llvm.bitreverse.i8(i8)
declare i8 @air.reverse_bits.i8(i8)
declare i32 @llvm.uadd.sat.i32(i32, i32)
declare i32 @llvm.usub.sat.i32(i32, i32)
declare i32 @llvm.sadd.sat.i32(i32, i32)
declare i32 @llvm.ssub.sat.i32(i32, i32)
declare i16 @llvm.uadd.sat.i16(i16, i16)
declare i16 @llvm.usub.sat.i16(i16, i16)
declare i16 @llvm.sadd.sat.i16(i16, i16)
declare i16 @llvm.ssub.sat.i16(i16, i16)
declare i32 @llvm.abs.i32(i32, i1)
declare i16 @llvm.abs.i16(i16, i1)
declare i32 @llvm.fshl.i32(i32, i32, i32)
declare i32 @llvm.fshr.i32(i32, i32, i32)
declare i16 @llvm.fshl.i16(i16, i16, i16)
declare i16 @llvm.fshr.i16(i16, i16, i16)
declare <4 x float> @air.unpack.unorm.rgb10a2.v4f32(i32)
declare <3 x float> @air.unpack.unorm.rgb9e5.v3f32(i32)

define <{ <4 x float> }> @bits_fs(<4 x float> %pos) local_unnamed_addr {
  %z32 = add i32 0, 0
  %z16 = add i16 0, 0
  %z8 = add i8 0, 0
  %v1 = add i32 %z32, 15733300
  %v2 = call i32 @llvm.ctpop.i32(i32 %v1)
  %v3 = icmp eq i32 %v2, 9
  %v4 = select i1 %v3, float 1.0, float 0.0
  %v5 = call i32 @llvm.ctlz.i32(i32 %v1, i1 false)
  %v6 = icmp eq i32 %v5, 8
  %v7 = select i1 %v6, float 1.0, float 0.0
  %v8 = call i32 @llvm.cttz.i32(i32 %v1, i1 true)
  %v9 = icmp eq i32 %v8, 2
  %v10 = select i1 %v9, float 1.0, float 0.0
  %v11 = call i32 @air.popcount.i32(i32 %v1)
  %v12 = icmp eq i32 %v11, 9
  %v13 = select i1 %v12, float 1.0, float 0.0
  %v14 = call i32 @air.clz.i32(i32 %v1)
  %v15 = icmp eq i32 %v14, 8
  %v16 = select i1 %v15, float 1.0, float 0.0
  %v17 = call i32 @air.ctz.i32(i32 %v1)
  %v18 = icmp eq i32 %v17, 2
  %v19 = select i1 %v18, float 1.0, float 0.0
  %v20 = call i32 @llvm.bitreverse.i32(i32 %v1)
  %v21 = icmp eq i32 %v20, 742919936
  %v22 = select i1 %v21, float 1.0, float 0.0
  %v23 = call i32 @air.reverse_bits.i32(i32 %v1)
  %v24 = icmp eq i32 %v23, 742919936
  %v25 = select i1 %v24, float 1.0, float 0.0
  %v26 = add i32 %z32, 0
  %v27 = call i32 @llvm.ctpop.i32(i32 %v26)
  %v28 = icmp eq i32 %v27, 0
  %v29 = select i1 %v28, float 1.0, float 0.0
  %v30 = call i32 @llvm.ctlz.i32(i32 %v26, i1 false)
  %v31 = icmp eq i32 %v30, 32
  %v32 = select i1 %v31, float 1.0, float 0.0
  %v33 = call i32 @llvm.cttz.i32(i32 %v26, i1 true)
  %v34 = icmp eq i32 %v33, 32
  %v35 = select i1 %v34, float 1.0, float 0.0
  %v36 = call i32 @air.popcount.i32(i32 %v26)
  %v37 = icmp eq i32 %v36, 0
  %v38 = select i1 %v37, float 1.0, float 0.0
  %v39 = call i32 @air.clz.i32(i32 %v26)
  %v40 = icmp eq i32 %v39, 32
  %v41 = select i1 %v40, float 1.0, float 0.0
  %v42 = call i32 @air.ctz.i32(i32 %v26)
  %v43 = icmp eq i32 %v42, 32
  %v44 = select i1 %v43, float 1.0, float 0.0
  %v45 = call i32 @llvm.bitreverse.i32(i32 %v26)
  %v46 = icmp eq i32 %v45, 0
  %v47 = select i1 %v46, float 1.0, float 0.0
  %v48 = call i32 @air.reverse_bits.i32(i32 %v26)
  %v49 = icmp eq i32 %v48, 0
  %v50 = select i1 %v49, float 1.0, float 0.0
  %v51 = add i32 %z32, 15733300
  %v52 = call i32 @llvm.bswap.i32(i32 %v51)
  %v53 = icmp eq i32 %v52, 873656320
  %v54 = select i1 %v53, float 1.0, float 0.0
  %v55 = add i16 %z16, 2832
  %v56 = call i16 @llvm.ctpop.i16(i16 %v55)
  %v57 = icmp eq i16 %v56, 4
  %v58 = select i1 %v57, float 1.0, float 0.0
  %v59 = call i16 @llvm.ctlz.i16(i16 %v55, i1 false)
  %v60 = icmp eq i16 %v59, 4
  %v61 = select i1 %v60, float 1.0, float 0.0
  %v62 = call i16 @llvm.cttz.i16(i16 %v55, i1 true)
  %v63 = icmp eq i16 %v62, 4
  %v64 = select i1 %v63, float 1.0, float 0.0
  %v65 = call i16 @air.popcount.i16(i16 %v55)
  %v66 = icmp eq i16 %v65, 4
  %v67 = select i1 %v66, float 1.0, float 0.0
  %v68 = call i16 @air.clz.i16(i16 %v55)
  %v69 = icmp eq i16 %v68, 4
  %v70 = select i1 %v69, float 1.0, float 0.0
  %v71 = call i16 @air.ctz.i16(i16 %v55)
  %v72 = icmp eq i16 %v71, 4
  %v73 = select i1 %v72, float 1.0, float 0.0
  %v74 = call i16 @llvm.bitreverse.i16(i16 %v55)
  %v75 = icmp eq i16 %v74, 2256
  %v76 = select i1 %v75, float 1.0, float 0.0
  %v77 = call i16 @air.reverse_bits.i16(i16 %v55)
  %v78 = icmp eq i16 %v77, 2256
  %v79 = select i1 %v78, float 1.0, float 0.0
  %v80 = add i16 %z16, 0
  %v81 = call i16 @llvm.ctpop.i16(i16 %v80)
  %v82 = icmp eq i16 %v81, 0
  %v83 = select i1 %v82, float 1.0, float 0.0
  %v84 = call i16 @llvm.ctlz.i16(i16 %v80, i1 false)
  %v85 = icmp eq i16 %v84, 16
  %v86 = select i1 %v85, float 1.0, float 0.0
  %v87 = call i16 @llvm.cttz.i16(i16 %v80, i1 true)
  %v88 = icmp eq i16 %v87, 16
  %v89 = select i1 %v88, float 1.0, float 0.0
  %v90 = call i16 @air.popcount.i16(i16 %v80)
  %v91 = icmp eq i16 %v90, 0
  %v92 = select i1 %v91, float 1.0, float 0.0
  %v93 = call i16 @air.clz.i16(i16 %v80)
  %v94 = icmp eq i16 %v93, 16
  %v95 = select i1 %v94, float 1.0, float 0.0
  %v96 = call i16 @air.ctz.i16(i16 %v80)
  %v97 = icmp eq i16 %v96, 16
  %v98 = select i1 %v97, float 1.0, float 0.0
  %v99 = call i16 @llvm.bitreverse.i16(i16 %v80)
  %v100 = icmp eq i16 %v99, 0
  %v101 = select i1 %v100, float 1.0, float 0.0
  %v102 = call i16 @air.reverse_bits.i16(i16 %v80)
  %v103 = icmp eq i16 %v102, 0
  %v104 = select i1 %v103, float 1.0, float 0.0
  %v105 = add i16 %z16, 2832
  %v106 = call i16 @llvm.bswap.i16(i16 %v105)
  %v107 = icmp eq i16 %v106, 4107
  %v108 = select i1 %v107, float 1.0, float 0.0
  %v109 = add i8 %z8, 44
  %v110 = call i8 @llvm.ctpop.i8(i8 %v109)
  %v111 = icmp eq i8 %v110, 3
  %v112 = select i1 %v111, float 1.0, float 0.0
  %v113 = call i8 @llvm.ctlz.i8(i8 %v109, i1 false)
  %v114 = icmp eq i8 %v113, 2
  %v115 = select i1 %v114, float 1.0, float 0.0
  %v116 = call i8 @llvm.cttz.i8(i8 %v109, i1 true)
  %v117 = icmp eq i8 %v116, 2
  %v118 = select i1 %v117, float 1.0, float 0.0
  %v119 = call i8 @air.popcount.i8(i8 %v109)
  %v120 = icmp eq i8 %v119, 3
  %v121 = select i1 %v120, float 1.0, float 0.0
  %v122 = call i8 @air.clz.i8(i8 %v109)
  %v123 = icmp eq i8 %v122, 2
  %v124 = select i1 %v123, float 1.0, float 0.0
  %v125 = call i8 @air.ctz.i8(i8 %v109)
  %v126 = icmp eq i8 %v125, 2
  %v127 = select i1 %v126, float 1.0, float 0.0
  %v128 = call i8 @llvm.bitreverse.i8(i8 %v109)
  %v129 = icmp eq i8 %v128, 52
  %v130 = select i1 %v129, float 1.0, float 0.0
  %v131 = call i8 @air.reverse_bits.i8(i8 %v109)
  %v132 = icmp eq i8 %v131, 52
  %v133 = select i1 %v132, float 1.0, float 0.0
  %v134 = add i8 %z8, 0
  %v135 = call i8 @llvm.ctpop.i8(i8 %v134)
  %v136 = icmp eq i8 %v135, 0
  %v137 = select i1 %v136, float 1.0, float 0.0
  %v138 = call i8 @llvm.ctlz.i8(i8 %v134, i1 false)
  %v139 = icmp eq i8 %v138, 8
  %v140 = select i1 %v139, float 1.0, float 0.0
  %v141 = call i8 @llvm.cttz.i8(i8 %v134, i1 true)
  %v142 = icmp eq i8 %v141, 8
  %v143 = select i1 %v142, float 1.0, float 0.0
  %v144 = call i8 @air.popcount.i8(i8 %v134)
  %v145 = icmp eq i8 %v144, 0
  %v146 = select i1 %v145, float 1.0, float 0.0
  %v147 = call i8 @air.clz.i8(i8 %v134)
  %v148 = icmp eq i8 %v147, 8
  %v149 = select i1 %v148, float 1.0, float 0.0
  %v150 = call i8 @air.ctz.i8(i8 %v134)
  %v151 = icmp eq i8 %v150, 8
  %v152 = select i1 %v151, float 1.0, float 0.0
  %v153 = call i8 @llvm.bitreverse.i8(i8 %v134)
  %v154 = icmp eq i8 %v153, 0
  %v155 = select i1 %v154, float 1.0, float 0.0
  %v156 = call i8 @air.reverse_bits.i8(i8 %v134)
  %v157 = icmp eq i8 %v156, 0
  %v158 = select i1 %v157, float 1.0, float 0.0
  %v159 = add i32 %z32, -2
  %v160 = add i32 %z32, 5
  %v161 = call i32 @llvm.uadd.sat.i32(i32 %v159, i32 %v160)
  %v162 = icmp eq i32 %v161, -1
  %v163 = select i1 %v162, float 1.0, float 0.0
  %v164 = add i32 %z32, 3
  %v165 = add i32 %z32, 5
  %v166 = call i32 @llvm.usub.sat.i32(i32 %v164, i32 %v165)
  %v167 = icmp eq i32 %v166, 0
  %v168 = select i1 %v167, float 1.0, float 0.0
  %v169 = add i32 %z32, 2147483000
  %v170 = add i32 %z32, 2000
  %v171 = call i32 @llvm.sadd.sat.i32(i32 %v169, i32 %v170)
  %v172 = icmp eq i32 %v171, 2147483647
  %v173 = select i1 %v172, float 1.0, float 0.0
  %v174 = add i32 %z32, -2147483000
  %v175 = add i32 %z32, 2000
  %v176 = call i32 @llvm.ssub.sat.i32(i32 %v174, i32 %v175)
  %v177 = icmp eq i32 %v176, -2147483648
  %v178 = select i1 %v177, float 1.0, float 0.0
  %v179 = add i16 %z16, -2
  %v180 = add i16 %z16, 5
  %v181 = call i16 @llvm.uadd.sat.i16(i16 %v179, i16 %v180)
  %v182 = icmp eq i16 %v181, -1
  %v183 = select i1 %v182, float 1.0, float 0.0
  %v184 = add i16 %z16, 3
  %v185 = add i16 %z16, 5
  %v186 = call i16 @llvm.usub.sat.i16(i16 %v184, i16 %v185)
  %v187 = icmp eq i16 %v186, 0
  %v188 = select i1 %v187, float 1.0, float 0.0
  %v189 = add i16 %z16, 32000
  %v190 = add i16 %z16, 2000
  %v191 = call i16 @llvm.sadd.sat.i16(i16 %v189, i16 %v190)
  %v192 = icmp eq i16 %v191, 32767
  %v193 = select i1 %v192, float 1.0, float 0.0
  %v194 = add i16 %z16, -32000
  %v195 = add i16 %z16, 2000
  %v196 = call i16 @llvm.ssub.sat.i16(i16 %v194, i16 %v195)
  %v197 = icmp eq i16 %v196, -32768
  %v198 = select i1 %v197, float 1.0, float 0.0
  %v199 = add i32 %z32, -77
  %v200 = call i32 @llvm.abs.i32(i32 %v199, i1 false)
  %v201 = icmp eq i32 %v200, 77
  %v202 = select i1 %v201, float 1.0, float 0.0
  %v203 = add i16 %z16, -77
  %v204 = call i16 @llvm.abs.i16(i16 %v203, i1 true)
  %v205 = icmp eq i16 %v204, 77
  %v206 = select i1 %v205, float 1.0, float 0.0
  %v207 = add i32 %z32, -2128394905
  %v208 = add i32 %z32, -1698898192
  %v209 = add i32 %z32, 0
  %v210 = call i32 @llvm.fshl.i32(i32 %v207, i32 %v208, i32 %v209)
  %v211 = icmp eq i32 %v210, -2128394905
  %v212 = select i1 %v211, float 1.0, float 0.0
  %v213 = add i32 %z32, -2128394905
  %v214 = add i32 %z32, -1698898192
  %v215 = add i32 %z32, 0
  %v216 = call i32 @llvm.fshr.i32(i32 %v213, i32 %v214, i32 %v215)
  %v217 = icmp eq i32 %v216, -1698898192
  %v218 = select i1 %v217, float 1.0, float 0.0
  %v219 = add i32 %z32, -2128394905
  %v220 = add i32 %z32, -1698898192
  %v221 = add i32 %z32, 5
  %v222 = call i32 @llvm.fshl.i32(i32 %v219, i32 %v220, i32 %v221)
  %v223 = icmp eq i32 %v222, 610839795
  %v224 = select i1 %v223, float 1.0, float 0.0
  %v225 = add i32 %z32, -2128394905
  %v226 = add i32 %z32, -1698898192
  %v227 = add i32 %z32, 5
  %v228 = call i32 @llvm.fshr.i32(i32 %v225, i32 %v226, i32 %v227)
  %v229 = icmp eq i32 %v228, 1020651255
  %v230 = select i1 %v229, float 1.0, float 0.0
  %v231 = add i32 %z32, -2128394905
  %v232 = add i32 %z32, -1698898192
  %v233 = add i32 %z32, 32
  %v234 = call i32 @llvm.fshl.i32(i32 %v231, i32 %v232, i32 %v233)
  %v235 = icmp eq i32 %v234, -2128394905
  %v236 = select i1 %v235, float 1.0, float 0.0
  %v237 = add i32 %z32, -2128394905
  %v238 = add i32 %z32, -1698898192
  %v239 = add i32 %z32, 32
  %v240 = call i32 @llvm.fshr.i32(i32 %v237, i32 %v238, i32 %v239)
  %v241 = icmp eq i32 %v240, -1698898192
  %v242 = select i1 %v241, float 1.0, float 0.0
  %v243 = add i32 %z32, -2128394905
  %v244 = add i32 %z32, -1698898192
  %v245 = add i32 %z32, 39
  %v246 = call i32 @llvm.fshl.i32(i32 %v243, i32 %v244, i32 %v245)
  %v247 = icmp eq i32 %v246, -1851608115
  %v248 = select i1 %v247, float 1.0, float 0.0
  %v249 = add i32 %z32, -2128394905
  %v250 = add i32 %z32, -1698898192
  %v251 = add i32 %z32, 39
  %v252 = call i32 @llvm.fshr.i32(i32 %v249, i32 %v250, i32 %v251)
  %v253 = icmp eq i32 %v252, -818579011
  %v254 = select i1 %v253, float 1.0, float 0.0
  %v255 = add i16 %z16, -32477
  %v256 = add i16 %z16, -25924
  %v257 = add i16 %z16, 0
  %v258 = call i16 @llvm.fshl.i16(i16 %v255, i16 %v256, i16 %v257)
  %v259 = icmp eq i16 %v258, -32477
  %v260 = select i1 %v259, float 1.0, float 0.0
  %v261 = add i16 %z16, -32477
  %v262 = add i16 %z16, -25924
  %v263 = add i16 %z16, 0
  %v264 = call i16 @llvm.fshr.i16(i16 %v261, i16 %v262, i16 %v263)
  %v265 = icmp eq i16 %v264, -25924
  %v266 = select i1 %v265, float 1.0, float 0.0
  %v267 = add i16 %z16, -32477
  %v268 = add i16 %z16, -25924
  %v269 = add i16 %z16, 5
  %v270 = call i16 @llvm.fshl.i16(i16 %v267, i16 %v268, i16 %v269)
  %v271 = icmp eq i16 %v270, 9331
  %v272 = select i1 %v271, float 1.0, float 0.0
  %v273 = add i16 %z16, -32477
  %v274 = add i16 %z16, -25924
  %v275 = add i16 %z16, 5
  %v276 = call i16 @llvm.fshr.i16(i16 %v273, i16 %v274, i16 %v275)
  %v277 = icmp eq i16 %v276, 7381
  %v278 = select i1 %v277, float 1.0, float 0.0
  %v279 = add i16 %z16, -32477
  %v280 = add i16 %z16, -25924
  %v281 = add i16 %z16, 16
  %v282 = call i16 @llvm.fshl.i16(i16 %v279, i16 %v280, i16 %v281)
  %v283 = icmp eq i16 %v282, -32477
  %v284 = select i1 %v283, float 1.0, float 0.0
  %v285 = add i16 %z16, -32477
  %v286 = add i16 %z16, -25924
  %v287 = add i16 %z16, 16
  %v288 = call i16 @llvm.fshr.i16(i16 %v285, i16 %v286, i16 %v287)
  %v289 = icmp eq i16 %v288, -25924
  %v290 = select i1 %v289, float 1.0, float 0.0
  %v291 = add i16 %z16, -32477
  %v292 = add i16 %z16, -25924
  %v293 = add i16 %z16, 23
  %v294 = call i16 @llvm.fshl.i16(i16 %v291, i16 %v292, i16 %v293)
  %v295 = icmp eq i16 %v294, -28211
  %v296 = select i1 %v295, float 1.0, float 0.0
  %v297 = add i16 %z16, -32477
  %v298 = add i16 %z16, -25924
  %v299 = add i16 %z16, 23
  %v300 = call i16 @llvm.fshr.i16(i16 %v297, i16 %v298, i16 %v299)
  %v301 = icmp eq i16 %v300, 18229
  %v302 = select i1 %v301, float 1.0, float 0.0
  %v303 = add i32 %z32, 2146436095
  %v304 = call <4 x float> @air.unpack.unorm.rgb10a2.v4f32(i32 %v303)
  %v305 = add i32 %z32, -2012937984
  %v306 = call <3 x float> @air.unpack.unorm.rgb9e5.v3f32(i32 %v305)
  %v307 = extractelement <4 x float> %v304, i64 0
  %v308 = fcmp oeq float %v307, 1.0
  %v309 = select i1 %v308, float 1.0, float 0.0
  %v310 = extractelement <4 x float> %v304, i64 1
  %v311 = fcmp oeq float %v310, 0.0
  %v312 = select i1 %v311, float 1.0, float 0.0
  %v313 = extractelement <4 x float> %v304, i64 2
  %v314 = fcmp oeq float %v313, 1.0
  %v315 = select i1 %v314, float 1.0, float 0.0
  %v317 = extractelement <4 x float> %v304, i64 3
  %v318 = fmul float %v317, 3.0
  %v319 = fcmp oeq float %v318, 1.0
  %v320 = select i1 %v319, float 1.0, float 0.0
  %v321 = extractelement <3 x float> %v306, i64 0
  %v322 = fcmp oeq float %v321, 2.0
  %v323 = select i1 %v322, float 1.0, float 0.0
  %v324 = extractelement <3 x float> %v306, i64 1
  %v325 = fcmp oeq float %v324, 1.0
  %v326 = select i1 %v325, float 1.0, float 0.0
  %v327 = extractelement <3 x float> %v306, i64 2
  %v328 = fcmp oeq float %v327, 0.0078125
  %v329 = select i1 %v328, float 1.0, float 0.0
  %v394 = fadd float 0.0, %v4
  %v395 = fadd float %v394, %v7
  %v396 = fadd float %v395, %v10
  %v397 = fadd float %v396, %v13
  %v398 = fadd float %v397, %v16
  %v399 = fadd float %v398, %v19
  %v400 = fadd float %v399, %v22
  %v401 = fadd float %v400, %v25
  %v402 = fadd float %v401, %v29
  %v403 = fadd float %v402, %v32
  %v404 = fadd float %v403, %v35
  %v405 = fadd float %v404, %v38
  %v406 = fadd float %v405, %v41
  %v407 = fadd float %v406, %v44
  %v408 = fadd float %v407, %v47
  %v409 = fadd float %v408, %v50
  %v410 = fadd float %v409, %v54
  %v411 = fadd float %v410, %v58
  %v412 = fadd float %v411, %v61
  %v413 = fadd float %v412, %v64
  %v414 = fadd float %v413, %v67
  %v415 = fadd float %v414, %v70
  %v416 = fadd float %v415, %v73
  %v417 = fadd float %v416, %v76
  %v418 = fadd float %v417, %v79
  %v419 = fadd float %v418, %v83
  %v420 = fadd float %v419, %v86
  %v421 = fadd float %v420, %v89
  %v422 = fadd float %v421, %v92
  %v423 = fadd float %v422, %v95
  %v424 = fadd float %v423, %v98
  %v425 = fadd float %v424, %v101
  %v426 = fadd float %v425, %v104
  %v427 = fadd float %v426, %v108
  %v428 = fadd float %v427, %v112
  %v429 = fadd float %v428, %v115
  %v430 = fadd float %v429, %v118
  %v431 = fadd float %v430, %v121
  %v432 = fadd float %v431, %v124
  %v433 = fadd float %v432, %v127
  %v434 = fadd float %v433, %v130
  %v435 = fadd float %v434, %v133
  %v436 = fadd float %v435, %v137
  %v437 = fadd float %v436, %v140
  %v438 = fadd float %v437, %v143
  %v439 = fadd float %v438, %v146
  %v440 = fadd float %v439, %v149
  %v441 = fadd float %v440, %v152
  %v442 = fadd float %v441, %v155
  %v443 = fadd float %v442, %v158
  %v444 = fdiv float %v443, 50.0
  %v445 = fadd float 0.0, %v163
  %v446 = fadd float %v445, %v168
  %v447 = fadd float %v446, %v173
  %v448 = fadd float %v447, %v178
  %v449 = fadd float %v448, %v183
  %v450 = fadd float %v449, %v188
  %v451 = fadd float %v450, %v193
  %v452 = fadd float %v451, %v198
  %v453 = fadd float %v452, %v202
  %v454 = fadd float %v453, %v206
  %v455 = fadd float %v454, %v212
  %v456 = fadd float %v455, %v218
  %v457 = fadd float %v456, %v224
  %v458 = fadd float %v457, %v230
  %v459 = fadd float %v458, %v236
  %v460 = fadd float %v459, %v242
  %v461 = fadd float %v460, %v248
  %v462 = fadd float %v461, %v254
  %v463 = fadd float %v462, %v260
  %v464 = fadd float %v463, %v266
  %v465 = fadd float %v464, %v272
  %v466 = fadd float %v465, %v278
  %v467 = fadd float %v466, %v284
  %v468 = fadd float %v467, %v290
  %v469 = fadd float %v468, %v296
  %v470 = fadd float %v469, %v302
  %v471 = fdiv float %v470, 26.0
  %v472 = fadd float 0.0, %v309
  %v473 = fadd float %v472, %v312
  %v474 = fadd float %v473, %v315
  %v475 = fadd float %v474, %v320
  %v476 = fadd float %v475, %v323
  %v477 = fadd float %v476, %v326
  %v478 = fadd float %v477, %v329
  %v479 = fdiv float %v478, 7.0
  %c0 = insertelement <4 x float> undef, float %v444, i64 0
  %c1 = insertelement <4 x float> %c0, float %v471, i64 1
  %c2 = insertelement <4 x float> %c1, float %v479, i64 2
  %c3 = insertelement <4 x float> %c2, float 1.0, i64 3
  %r = insertvalue <{ <4 x float> }> undef, <4 x float> %c3, 0
  ret <{ <4 x float> }> %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @bits_fs, !3, !4}
!3 = !{!5}
!4 = !{!6}
!5 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
