// =============================================================================
// zstd_fse_rom.sv — RFC 8878 Predefined FSE Compression Lookup Functions
// Auto-generated and exhaustively verified against libzstd FSE_buildCTable_wksp.
// =============================================================================

function automatic logic [6:0] fse_ll_state_tbl(input logic [5:0] idx);
    case (idx)
        6'd0: fse_ll_state_tbl = 7'd64;
        6'd1: fse_ll_state_tbl = 7'd65;
        6'd2: fse_ll_state_tbl = 7'd86;
        6'd3: fse_ll_state_tbl = 7'd107;
        6'd4: fse_ll_state_tbl = 7'd66;
        6'd5: fse_ll_state_tbl = 7'd87;
        6'd6: fse_ll_state_tbl = 7'd108;
        6'd7: fse_ll_state_tbl = 7'd88;
        6'd8: fse_ll_state_tbl = 7'd109;
        6'd9: fse_ll_state_tbl = 7'd67;
        6'd10: fse_ll_state_tbl = 7'd110;
        6'd11: fse_ll_state_tbl = 7'd68;
        6'd12: fse_ll_state_tbl = 7'd89;
        6'd13: fse_ll_state_tbl = 7'd90;
        6'd14: fse_ll_state_tbl = 7'd111;
        6'd15: fse_ll_state_tbl = 7'd69;
        6'd16: fse_ll_state_tbl = 7'd112;
        6'd17: fse_ll_state_tbl = 7'd70;
        6'd18: fse_ll_state_tbl = 7'd91;
        6'd19: fse_ll_state_tbl = 7'd92;
        6'd20: fse_ll_state_tbl = 7'd113;
        6'd21: fse_ll_state_tbl = 7'd71;
        6'd22: fse_ll_state_tbl = 7'd114;
        6'd23: fse_ll_state_tbl = 7'd72;
        6'd24: fse_ll_state_tbl = 7'd93;
        6'd25: fse_ll_state_tbl = 7'd94;
        6'd26: fse_ll_state_tbl = 7'd115;
        6'd27: fse_ll_state_tbl = 7'd73;
        6'd28: fse_ll_state_tbl = 7'd116;
        6'd29: fse_ll_state_tbl = 7'd95;
        6'd30: fse_ll_state_tbl = 7'd74;
        6'd31: fse_ll_state_tbl = 7'd117;
        6'd32: fse_ll_state_tbl = 7'd75;
        6'd33: fse_ll_state_tbl = 7'd96;
        6'd34: fse_ll_state_tbl = 7'd97;
        6'd35: fse_ll_state_tbl = 7'd118;
        6'd36: fse_ll_state_tbl = 7'd76;
        6'd37: fse_ll_state_tbl = 7'd119;
        6'd38: fse_ll_state_tbl = 7'd77;
        6'd39: fse_ll_state_tbl = 7'd98;
        6'd40: fse_ll_state_tbl = 7'd99;
        6'd41: fse_ll_state_tbl = 7'd120;
        6'd42: fse_ll_state_tbl = 7'd78;
        6'd43: fse_ll_state_tbl = 7'd121;
        6'd44: fse_ll_state_tbl = 7'd79;
        6'd45: fse_ll_state_tbl = 7'd100;
        6'd46: fse_ll_state_tbl = 7'd101;
        6'd47: fse_ll_state_tbl = 7'd122;
        6'd48: fse_ll_state_tbl = 7'd80;
        6'd49: fse_ll_state_tbl = 7'd123;
        6'd50: fse_ll_state_tbl = 7'd81;
        6'd51: fse_ll_state_tbl = 7'd102;
        6'd52: fse_ll_state_tbl = 7'd103;
        6'd53: fse_ll_state_tbl = 7'd82;
        6'd54: fse_ll_state_tbl = 7'd104;
        6'd55: fse_ll_state_tbl = 7'd83;
        6'd56: fse_ll_state_tbl = 7'd105;
        6'd57: fse_ll_state_tbl = 7'd84;
        6'd58: fse_ll_state_tbl = 7'd106;
        6'd59: fse_ll_state_tbl = 7'd85;
        6'd60: fse_ll_state_tbl = 7'd127;
        6'd61: fse_ll_state_tbl = 7'd126;
        6'd62: fse_ll_state_tbl = 7'd125;
        6'd63: fse_ll_state_tbl = 7'd124;
        default: fse_ll_state_tbl = 7'd64;
    endcase
endfunction

function automatic logic [6:0] fse_ll_init_state(input logic [5:0] sym);
    case (sym)
        6'd0: fse_ll_init_state = 7'd64;
        6'd1: fse_ll_init_state = 7'd66;
        6'd2: fse_ll_init_state = 7'd88;
        6'd3: fse_ll_init_state = 7'd67;
        6'd4: fse_ll_init_state = 7'd68;
        6'd5: fse_ll_init_state = 7'd90;
        6'd6: fse_ll_init_state = 7'd69;
        6'd7: fse_ll_init_state = 7'd70;
        6'd8: fse_ll_init_state = 7'd92;
        6'd9: fse_ll_init_state = 7'd71;
        6'd10: fse_ll_init_state = 7'd72;
        6'd11: fse_ll_init_state = 7'd94;
        6'd12: fse_ll_init_state = 7'd73;
        6'd13: fse_ll_init_state = 7'd95;
        6'd14: fse_ll_init_state = 7'd74;
        6'd15: fse_ll_init_state = 7'd117;
        6'd16: fse_ll_init_state = 7'd75;
        6'd17: fse_ll_init_state = 7'd97;
        6'd18: fse_ll_init_state = 7'd76;
        6'd19: fse_ll_init_state = 7'd77;
        6'd20: fse_ll_init_state = 7'd99;
        6'd21: fse_ll_init_state = 7'd78;
        6'd22: fse_ll_init_state = 7'd79;
        6'd23: fse_ll_init_state = 7'd101;
        6'd24: fse_ll_init_state = 7'd80;
        6'd25: fse_ll_init_state = 7'd81;
        6'd26: fse_ll_init_state = 7'd82;
        6'd27: fse_ll_init_state = 7'd83;
        6'd28: fse_ll_init_state = 7'd105;
        6'd29: fse_ll_init_state = 7'd84;
        6'd30: fse_ll_init_state = 7'd106;
        6'd31: fse_ll_init_state = 7'd85;
        6'd32: fse_ll_init_state = 7'd127;
        6'd33: fse_ll_init_state = 7'd126;
        6'd34: fse_ll_init_state = 7'd125;
        6'd35: fse_ll_init_state = 7'd124;
        default: fse_ll_init_state = 7'd64;
    endcase
endfunction

function automatic logic [9:0] fse_ll_step(input logic [6:0] st, input logic [5:0] sym);
    logic [2:0] max_b;
    logic [7:0] min_st;
    logic signed [7:0] dfs;
    logic [2:0] nb;
    /* verilator lint_off UNUSED */
    logic signed [7:0] idx_s;
    /* verilator lint_on UNUSED */
    logic [6:0] nxt;
    begin
        case (sym)
            6'd0: begin max_b = 3'd5; min_st = 8'd128; dfs = -8'sd4; end
            6'd1: begin max_b = 3'd5; min_st = 8'd96; dfs = 8'sd1; end
            6'd2: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd5; end
            6'd3: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd7; end
            6'd4: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd9; end
            6'd5: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd11; end
            6'd6: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd13; end
            6'd7: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd15; end
            6'd8: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd17; end
            6'd9: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd19; end
            6'd10: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd21; end
            6'd11: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd23; end
            6'd12: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd25; end
            6'd13: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd28; end
            6'd14: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd29; end
            6'd15: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd30; end
            6'd16: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd30; end
            6'd17: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd32; end
            6'd18: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd34; end
            6'd19: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd36; end
            6'd20: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd38; end
            6'd21: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd40; end
            6'd22: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd42; end
            6'd23: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd44; end
            6'd24: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd46; end
            6'd25: begin max_b = 3'd5; min_st = 8'd96; dfs = 8'sd47; end
            6'd26: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd51; end
            6'd27: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd54; end
            6'd28: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd55; end
            6'd29: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd56; end
            6'd30: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd57; end
            6'd31: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd58; end
            6'd32: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd59; end
            6'd33: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd60; end
            6'd34: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd61; end
            6'd35: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd62; end
            default: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd0; end
        endcase
        nb = ({1'd0, st} >= min_st) ? max_b : (max_b - 3'd1);
        idx_s = $signed({1'd0, (st >> nb)}) + dfs;
        nxt = fse_ll_state_tbl(idx_s[5:0]);
        fse_ll_step = {nb, nxt};
    end
endfunction

function automatic logic [6:0] fse_ml_state_tbl(input logic [5:0] idx);
    case (idx)
        6'd0: fse_ml_state_tbl = 7'd64;
        6'd1: fse_ml_state_tbl = 7'd65;
        6'd2: fse_ml_state_tbl = 7'd86;
        6'd3: fse_ml_state_tbl = 7'd107;
        6'd4: fse_ml_state_tbl = 7'd108;
        6'd5: fse_ml_state_tbl = 7'd66;
        6'd6: fse_ml_state_tbl = 7'd87;
        6'd7: fse_ml_state_tbl = 7'd109;
        6'd8: fse_ml_state_tbl = 7'd67;
        6'd9: fse_ml_state_tbl = 7'd88;
        6'd10: fse_ml_state_tbl = 7'd89;
        6'd11: fse_ml_state_tbl = 7'd110;
        6'd12: fse_ml_state_tbl = 7'd68;
        6'd13: fse_ml_state_tbl = 7'd111;
        6'd14: fse_ml_state_tbl = 7'd69;
        6'd15: fse_ml_state_tbl = 7'd90;
        6'd16: fse_ml_state_tbl = 7'd91;
        6'd17: fse_ml_state_tbl = 7'd112;
        6'd18: fse_ml_state_tbl = 7'd70;
        6'd19: fse_ml_state_tbl = 7'd113;
        6'd20: fse_ml_state_tbl = 7'd92;
        6'd21: fse_ml_state_tbl = 7'd71;
        6'd22: fse_ml_state_tbl = 7'd114;
        6'd23: fse_ml_state_tbl = 7'd93;
        6'd24: fse_ml_state_tbl = 7'd72;
        6'd25: fse_ml_state_tbl = 7'd115;
        6'd26: fse_ml_state_tbl = 7'd94;
        6'd27: fse_ml_state_tbl = 7'd73;
        6'd28: fse_ml_state_tbl = 7'd116;
        6'd29: fse_ml_state_tbl = 7'd95;
        6'd30: fse_ml_state_tbl = 7'd74;
        6'd31: fse_ml_state_tbl = 7'd117;
        6'd32: fse_ml_state_tbl = 7'd96;
        6'd33: fse_ml_state_tbl = 7'd75;
        6'd34: fse_ml_state_tbl = 7'd118;
        6'd35: fse_ml_state_tbl = 7'd97;
        6'd36: fse_ml_state_tbl = 7'd76;
        6'd37: fse_ml_state_tbl = 7'd119;
        6'd38: fse_ml_state_tbl = 7'd98;
        6'd39: fse_ml_state_tbl = 7'd77;
        6'd40: fse_ml_state_tbl = 7'd120;
        6'd41: fse_ml_state_tbl = 7'd99;
        6'd42: fse_ml_state_tbl = 7'd78;
        6'd43: fse_ml_state_tbl = 7'd100;
        6'd44: fse_ml_state_tbl = 7'd79;
        6'd45: fse_ml_state_tbl = 7'd101;
        6'd46: fse_ml_state_tbl = 7'd80;
        6'd47: fse_ml_state_tbl = 7'd102;
        6'd48: fse_ml_state_tbl = 7'd81;
        6'd49: fse_ml_state_tbl = 7'd103;
        6'd50: fse_ml_state_tbl = 7'd82;
        6'd51: fse_ml_state_tbl = 7'd104;
        6'd52: fse_ml_state_tbl = 7'd83;
        6'd53: fse_ml_state_tbl = 7'd105;
        6'd54: fse_ml_state_tbl = 7'd84;
        6'd55: fse_ml_state_tbl = 7'd106;
        6'd56: fse_ml_state_tbl = 7'd85;
        6'd57: fse_ml_state_tbl = 7'd127;
        6'd58: fse_ml_state_tbl = 7'd126;
        6'd59: fse_ml_state_tbl = 7'd125;
        6'd60: fse_ml_state_tbl = 7'd124;
        6'd61: fse_ml_state_tbl = 7'd123;
        6'd62: fse_ml_state_tbl = 7'd122;
        6'd63: fse_ml_state_tbl = 7'd121;
        default: fse_ml_state_tbl = 7'd64;
    endcase
endfunction

function automatic logic [6:0] fse_ml_init_state(input logic [5:0] sym);
    case (sym)
        6'd0: fse_ml_init_state = 7'd64;
        6'd1: fse_ml_init_state = 7'd65;
        6'd2: fse_ml_init_state = 7'd66;
        6'd3: fse_ml_init_state = 7'd67;
        6'd4: fse_ml_init_state = 7'd89;
        6'd5: fse_ml_init_state = 7'd68;
        6'd6: fse_ml_init_state = 7'd69;
        6'd7: fse_ml_init_state = 7'd91;
        6'd8: fse_ml_init_state = 7'd70;
        6'd9: fse_ml_init_state = 7'd92;
        6'd10: fse_ml_init_state = 7'd71;
        6'd11: fse_ml_init_state = 7'd114;
        6'd12: fse_ml_init_state = 7'd93;
        6'd13: fse_ml_init_state = 7'd72;
        6'd14: fse_ml_init_state = 7'd115;
        6'd15: fse_ml_init_state = 7'd94;
        6'd16: fse_ml_init_state = 7'd73;
        6'd17: fse_ml_init_state = 7'd116;
        6'd18: fse_ml_init_state = 7'd95;
        6'd19: fse_ml_init_state = 7'd74;
        6'd20: fse_ml_init_state = 7'd117;
        6'd21: fse_ml_init_state = 7'd96;
        6'd22: fse_ml_init_state = 7'd75;
        6'd23: fse_ml_init_state = 7'd118;
        6'd24: fse_ml_init_state = 7'd97;
        6'd25: fse_ml_init_state = 7'd76;
        6'd26: fse_ml_init_state = 7'd119;
        6'd27: fse_ml_init_state = 7'd98;
        6'd28: fse_ml_init_state = 7'd77;
        6'd29: fse_ml_init_state = 7'd120;
        6'd30: fse_ml_init_state = 7'd99;
        6'd31: fse_ml_init_state = 7'd78;
        6'd32: fse_ml_init_state = 7'd100;
        6'd33: fse_ml_init_state = 7'd79;
        6'd34: fse_ml_init_state = 7'd101;
        6'd35: fse_ml_init_state = 7'd80;
        6'd36: fse_ml_init_state = 7'd102;
        6'd37: fse_ml_init_state = 7'd81;
        6'd38: fse_ml_init_state = 7'd103;
        6'd39: fse_ml_init_state = 7'd82;
        6'd40: fse_ml_init_state = 7'd104;
        6'd41: fse_ml_init_state = 7'd83;
        6'd42: fse_ml_init_state = 7'd105;
        6'd43: fse_ml_init_state = 7'd84;
        6'd44: fse_ml_init_state = 7'd106;
        6'd45: fse_ml_init_state = 7'd85;
        6'd46: fse_ml_init_state = 7'd127;
        6'd47: fse_ml_init_state = 7'd126;
        6'd48: fse_ml_init_state = 7'd125;
        6'd49: fse_ml_init_state = 7'd124;
        6'd50: fse_ml_init_state = 7'd123;
        6'd51: fse_ml_init_state = 7'd122;
        6'd52: fse_ml_init_state = 7'd121;
        default: fse_ml_init_state = 7'd64;
    endcase
endfunction

function automatic logic [9:0] fse_ml_step(input logic [6:0] st, input logic [5:0] sym);
    logic [2:0] max_b;
    logic [7:0] min_st;
    logic signed [7:0] dfs;
    logic [2:0] nb;
    /* verilator lint_off UNUSED */
    logic signed [7:0] idx_s;
    /* verilator lint_on UNUSED */
    logic [6:0] nxt;
    begin
        case (sym)
            6'd0: begin max_b = 3'd6; min_st = 8'd64; dfs = -8'sd1; end
            6'd1: begin max_b = 3'd5; min_st = 8'd128; dfs = -8'sd3; end
            6'd2: begin max_b = 3'd5; min_st = 8'd96; dfs = 8'sd2; end
            6'd3: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd6; end
            6'd4: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd8; end
            6'd5: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd10; end
            6'd6: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd12; end
            6'd7: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd14; end
            6'd8: begin max_b = 3'd6; min_st = 8'd128; dfs = 8'sd16; end
            6'd9: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd19; end
            6'd10: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd20; end
            6'd11: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd21; end
            6'd12: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd22; end
            6'd13: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd23; end
            6'd14: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd24; end
            6'd15: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd25; end
            6'd16: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd26; end
            6'd17: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd27; end
            6'd18: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd28; end
            6'd19: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd29; end
            6'd20: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd30; end
            6'd21: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd31; end
            6'd22: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd32; end
            6'd23: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd33; end
            6'd24: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd34; end
            6'd25: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd35; end
            6'd26: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd36; end
            6'd27: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd37; end
            6'd28: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd38; end
            6'd29: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd39; end
            6'd30: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd40; end
            6'd31: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd41; end
            6'd32: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd42; end
            6'd33: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd43; end
            6'd34: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd44; end
            6'd35: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd45; end
            6'd36: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd46; end
            6'd37: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd47; end
            6'd38: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd48; end
            6'd39: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd49; end
            6'd40: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd50; end
            6'd41: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd51; end
            6'd42: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd52; end
            6'd43: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd53; end
            6'd44: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd54; end
            6'd45: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd55; end
            6'd46: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd56; end
            6'd47: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd57; end
            6'd48: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd58; end
            6'd49: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd59; end
            6'd50: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd60; end
            6'd51: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd61; end
            6'd52: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd62; end
            default: begin max_b = 3'd6; min_st = 8'd64; dfs = 8'sd0; end
        endcase
        nb = ({1'd0, st} >= min_st) ? max_b : (max_b - 3'd1);
        idx_s = $signed({1'd0, (st >> nb)}) + dfs;
        nxt = fse_ml_state_tbl(idx_s[5:0]);
        fse_ml_step = {nb, nxt};
    end
endfunction

function automatic logic [5:0] fse_of_state_tbl(input logic [4:0] idx);
    case (idx)
        5'd0: fse_of_state_tbl = 6'd32;
        5'd1: fse_of_state_tbl = 6'd55;
        5'd2: fse_of_state_tbl = 6'd46;
        5'd3: fse_of_state_tbl = 6'd37;
        5'd4: fse_of_state_tbl = 6'd51;
        5'd5: fse_of_state_tbl = 6'd42;
        5'd6: fse_of_state_tbl = 6'd33;
        5'd7: fse_of_state_tbl = 6'd56;
        5'd8: fse_of_state_tbl = 6'd38;
        5'd9: fse_of_state_tbl = 6'd47;
        5'd10: fse_of_state_tbl = 6'd43;
        5'd11: fse_of_state_tbl = 6'd52;
        5'd12: fse_of_state_tbl = 6'd34;
        5'd13: fse_of_state_tbl = 6'd57;
        5'd14: fse_of_state_tbl = 6'd48;
        5'd15: fse_of_state_tbl = 6'd39;
        5'd16: fse_of_state_tbl = 6'd53;
        5'd17: fse_of_state_tbl = 6'd44;
        5'd18: fse_of_state_tbl = 6'd35;
        5'd19: fse_of_state_tbl = 6'd58;
        5'd20: fse_of_state_tbl = 6'd49;
        5'd21: fse_of_state_tbl = 6'd40;
        5'd22: fse_of_state_tbl = 6'd54;
        5'd23: fse_of_state_tbl = 6'd45;
        5'd24: fse_of_state_tbl = 6'd36;
        5'd25: fse_of_state_tbl = 6'd50;
        5'd26: fse_of_state_tbl = 6'd41;
        5'd27: fse_of_state_tbl = 6'd63;
        5'd28: fse_of_state_tbl = 6'd62;
        5'd29: fse_of_state_tbl = 6'd61;
        5'd30: fse_of_state_tbl = 6'd60;
        5'd31: fse_of_state_tbl = 6'd59;
        default: fse_of_state_tbl = 6'd32;
    endcase
endfunction

function automatic logic [5:0] fse_of_init_state(input logic [5:0] sym);
    case (sym)
        6'd0: fse_of_init_state = 6'd32;
        6'd1: fse_of_init_state = 6'd55;
        6'd2: fse_of_init_state = 6'd46;
        6'd3: fse_of_init_state = 6'd37;
        6'd4: fse_of_init_state = 6'd51;
        6'd5: fse_of_init_state = 6'd42;
        6'd6: fse_of_init_state = 6'd33;
        6'd7: fse_of_init_state = 6'd38;
        6'd8: fse_of_init_state = 6'd43;
        6'd9: fse_of_init_state = 6'd34;
        6'd10: fse_of_init_state = 6'd57;
        6'd11: fse_of_init_state = 6'd48;
        6'd12: fse_of_init_state = 6'd39;
        6'd13: fse_of_init_state = 6'd53;
        6'd14: fse_of_init_state = 6'd44;
        6'd15: fse_of_init_state = 6'd35;
        6'd16: fse_of_init_state = 6'd58;
        6'd17: fse_of_init_state = 6'd49;
        6'd18: fse_of_init_state = 6'd40;
        6'd19: fse_of_init_state = 6'd54;
        6'd20: fse_of_init_state = 6'd45;
        6'd21: fse_of_init_state = 6'd36;
        6'd22: fse_of_init_state = 6'd50;
        6'd23: fse_of_init_state = 6'd41;
        6'd24: fse_of_init_state = 6'd63;
        6'd25: fse_of_init_state = 6'd62;
        6'd26: fse_of_init_state = 6'd61;
        6'd27: fse_of_init_state = 6'd60;
        6'd28: fse_of_init_state = 6'd59;
        default: fse_of_init_state = 6'd32;
    endcase
endfunction

function automatic logic [8:0] fse_of_step(input logic [5:0] st, input logic [5:0] sym);
    logic [2:0] max_b;
    logic [7:0] min_st;
    logic signed [7:0] dfs;
    logic [2:0] nb;
    /* verilator lint_off UNUSED */
    logic signed [7:0] idx_s;
    /* verilator lint_on UNUSED */
    logic [5:0] nxt;
    begin
        case (sym)
            6'd0: begin max_b = 3'd5; min_st = 8'd32; dfs = -8'sd1; end
            6'd1: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd0; end
            6'd2: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd1; end
            6'd3: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd2; end
            6'd4: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd3; end
            6'd5: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd4; end
            6'd6: begin max_b = 3'd5; min_st = 8'd64; dfs = 8'sd4; end
            6'd7: begin max_b = 3'd5; min_st = 8'd64; dfs = 8'sd6; end
            6'd8: begin max_b = 3'd5; min_st = 8'd64; dfs = 8'sd8; end
            6'd9: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd11; end
            6'd10: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd12; end
            6'd11: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd13; end
            6'd12: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd14; end
            6'd13: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd15; end
            6'd14: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd16; end
            6'd15: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd17; end
            6'd16: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd18; end
            6'd17: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd19; end
            6'd18: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd20; end
            6'd19: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd21; end
            6'd20: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd22; end
            6'd21: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd23; end
            6'd22: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd24; end
            6'd23: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd25; end
            6'd24: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd26; end
            6'd25: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd27; end
            6'd26: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd28; end
            6'd27: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd29; end
            6'd28: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd30; end
            default: begin max_b = 3'd5; min_st = 8'd32; dfs = 8'sd0; end
        endcase
        nb = ({2'd0, st} >= min_st) ? max_b : (max_b - 3'd1);
        idx_s = $signed({2'd0, (st >> nb)}) + dfs;
        nxt = fse_of_state_tbl(idx_s[4:0]);
        fse_of_step = {nb, nxt};
    end
endfunction

