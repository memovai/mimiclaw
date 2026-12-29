local weights = {
    [===[LWNNJMLLGIIJHPJDIFJWONNIPTLNEASPRTVURITQWVVJOOKKKPQIPGQKIaKRIPQ`W>OZUEHPWTNYYGZSRNMLXTBOQ_9S[ZHEKD=MkXEYaXJ@NE>[OUEZXQJcSWGQSQVT[;IMUQHL;VWZONBMLKVKSWRFMOIGKLXSSLLPOJ\KU9M]VUSS0FR`6QPc;GIIDHOFIOOJFLPI]===],
    [===[KNUUQNNSZQLUFFENU\HWaOQATXCH[XFHKXTTWSEKLIOUTSNNN>_SGZLSPRINL=JIVQIPJNCHKSQQOZPKHCFLRROFKKUE:]QMg]<MZ[<TRHB?YPILOQXKMMWNQVXGHPXJPQUA/TPI]B@QSL>LUPWXREXONQVYSOVV[UQNMPSPaRJJXIPNHRFL\BLGMOQLUIbJOLKQWGVV]===],
    [===[KOIHMQQJ=RG\SUVSBGRTLSGYLQTNMLb\RFHGGMMTFOLIMW\FTEEB?Le\[GHJ8RQ_`N9KN;QVYWNHEQ9OMM_ILPSKELS:ILrNLTQZJGT@V]LIGV;DJT]RJXVKQUTSVQLX[T8O_]JG9NK[XlTF:PPfbVTF?LcLXSkUIOCORUTMK8IRFTONFKZQHOXM@?T^aQe\LJXQTIXX]===],
    [===[SRUUORTUKVV^PPL\YWZNGCJhO8MLENTVUENWJENTSMPLGPWULLR19Wc[Y^SAAH_PVYOFMYGFdH?EJT@RZN]ODSYQgNG=8EUSSfGG=DW_@T]^LZiUOKFJ@HEMXJXSPAEURS[JB6L[GMWYD?Zj[\<I>EBOUWDJEKBLMCSORLPXBWXNPG_IVgNH>TR@Z\MUC^HGRULLJVKF]===],
    [===[KIOOOQPPVENZWFMN]KMSVJF=SXOOMS<<OYTOLUUMEF]PNKFRXcSdaG9>TTKIgU7BQ^IT[K7DEYPOUS`EETJQT:GW3[NamHSH>6hKCTIT_TZMbLEAIOZSOIYICHNPLRYR8MN\OQRFZQJKKPWMP@YHQR[MKQYHQFNVPOSRQTGI]USPSYJNdG>P^PGCZCOQXITYUOVOOQWY]===],
    [===[LJMMRNLIS@XFRSMGUINIS]SBRXVR[]LFLPOEQSLFLK>OSHGOMKNYdO?PB?URaJQH4;_MPX|T9M[CIXbGPLWWGRYRcMXlRDQPKHO[GOUEV9MY>6]OIGKOJELYPOZQFYNMRYnL>BQQ\VRTCJOOIYCCLP<\POITMKJRLLSOJOHMGZ`OBJSYZXVGIOOJT^NDDZ@EXUKQWWNR]===],
    [===[\ROQSPNQ[RDR_XPMWN>NWQNNNLDNSYNXQQESZYPS]PGMTRNKORHLVMI6?QAOS]A;;JUL<]^[HIHNMFRKY[ITWTHORU=FUH5CIWgeIRE@MHYaGEUWSNMPTQNKXOLTQLRU\E@U]OEWQRMXYRRLLROWV^PTQPJL?WMKJHMMMLRITCHHNFTU0@QLJNVbEMWIIINNMNQNLMOG]===],
    [===[MPPTPMOT[SUIJR\WQMGJLRVQNEKNUIIMPPKLIJPPPT[YKEVT`=SS;B`\YFQG=Kh`^\]?FQ=[KSPHJMEPRJTFCWUMZGT8Aii_TM.6U=RG`\MRMWRQQMT>YMJLPIGFHYKEPPJCeTaSOJS;TFGFCA[NK[^NPMQK^TQEJ\JJJSNRDcAEO`<CeNLNeTDPbV>NVJBUKJIOSOCH]===],
    [===[SPQMOOPNLWPDMCGOD\UMHMOXKRZZJGQPKNSLJYSKRRNQPYLRC\DXSXCVO:]Y_OOOOUVPZROIUGQ^VLJ]IPJTUEDRFMZ^QRGZWJUaJMGM0ZQTR`ZVWWJV:VTMATDMYIJPOZ4OPjCCHHXJiJTOUXD]LCTLZFCYPC?JQQRRWIQYL9XWT@SVOQMPHU^UJVMKCWMRHTRHLUOC]===],
    [===[NJHILNNLBTU<EUYM@KcG@LYUKOYNKIXUJGPQSDOQJUJLNJNPF^NS_ULML[WbQXLJDLG^ULUJPFWYTFPSKU>ORPWOFA]^Z?-OIMc9YYn\99ECVRGGRIENfTJFMGMPQIIA8Nk`R=\[`YJ;4USNbLS8I@<UPPQUO]FJPTUPMPCMKmKLLSEK`OZNaICKWK\WZHGPSJJYJIH\]===],
}
local bias = {1.521445, 2.453636, 1.225788, -1.311881, -1.515556, 1.143402, 0.003386, 1.324133, -4.829436, -0.014917}
-- End trained parameters

-- One hex digit per pixel, row-major. The runtime checks shape and alphabet.
local pixels, h = {}, {}
for i = 1, 784 do pixels[i] = tonumber(input:sub(i, i), 16) end
for i = 1, 200 do h[i] = 0 end

-- Split each gradient between adjacent axial and diagonal orientations,
-- then distribute its vote between up to four cells centred 5 pixels apart.
for y = 1, 26 do
    for x = 1, 26 do
        local p = y*28 + x + 1
        local dx = pixels[p+1] - pixels[p-1]
        local dy = pixels[p+28] - pixels[p-28]
        local ax, ay = math.abs(dx), math.abs(dy)
        if ax + ay > 0 then
            local a = ax >= ay and (dx > 0 and 1 or 5) or (dy > 0 and 3 or 7)
            local d = dy > 0 and (dx > 0 and 2 or 4) or (dx > 0 and 8 or 6)
            local va, vd = 5*math.abs(ax-ay), 7*math.min(ax,ay)
            local cx, cy = (2*x-7)//10, (2*y-7)//10
            for j = math.max(0,cy), math.min(4,cy+1) do
                for i = math.max(0,cx), math.min(4,cx+1) do
                    local w = (10-math.abs(2*x-7-10*i)) * (10-math.abs(2*y-7-10*j))
                    local k = (j*5+i)*8
                    h[k+a], h[k+d] = h[k+a]+w*va, h[k+d]+w*vd
                end
            end
        end
    end
end

local total = 0
for i = 1, 200 do total = total + h[i] end
if total == 0 then error("no gradient") end
for i = 1, 200 do h[i] = math.sqrt(h[i]/total) end

local digit, best, second = nil, -math.huge, -math.huge
for c = 1, 10 do
    local score, row = bias[c], weights[c]
    if params then
        -- HGE0 stores feature-major signed nibbles and nine Q8 offsets.
        -- Class zero is the reference, with an implicit score of zero.
        score = 0
        if c > 1 then
            score = string.unpack("<i2", params, 901+2*(c-2))/256
            for i = 1, 200 do
                local k = (i-1)*9+c-2
                local pair = params:byte(k//2+1)
                local v = k%2 == 0 and (pair >> 4) or (pair & 15)
                score = score + h[i]*((v ~ 8)-8)
            end
        end
    else
        for i = 1, 200 do score = score + h[i]*(row:byte(i)-79) end
    end
    if score > best then
        digit, second, best = c-1, best, score
    elseif score > second then
        second = score
    end
end
return digit, best-second
