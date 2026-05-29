// Fully synthesizable parallel example for exercising V3OrderParallel.
// No testbench code is emitted; this is pure RTL.
module complex_parallel_design(
    input  logic         clk,
    input  logic         reset,
    input  logic         start,
    input  logic [15:0]  data_in,
    output logic         ready,
    output logic         busy,
    output logic [15:0]  result
);

    // Shared state across multiple always_ff blocks to create cross-task dependencies.
    logic [15:0] stage1_reg;
    logic         stage1_valid;
    logic [15:0] stage4_reg;
    logic         stage4_valid;
    logic [2:0]  cycle_count;

    // Level 2 combinational intermediate value
    logic [15:0] stage2_comb;

    // Level 3 combinational transformation
    logic [15:0] stage3_comb;

    // Level 5 final gating
    logic [3:0]  stage5_comb;

    // Level 1: Capture incoming data once per handshake
    always_ff @(posedge clk) begin
        if (reset) begin
            stage1_reg   <= 16'h0000;
            stage1_valid <= 1'b0;
            cycle_count  <= 3'd0;
        end else begin
            stage1_valid <= start;
            if (start) begin
                stage1_reg <= data_in;
            end
            if (start && !busy) begin
                cycle_count <= cycle_count + 3'd1;
            end
        end
    end

    // Level 2: First combinational transformation of the captured sample
    always_comb begin
        // Introduce data-dependent selection path to force a fan-in/fan-out
        if (stage1_valid && (stage1_reg[0] ^ stage1_reg[4])) begin
            stage2_comb = {stage1_reg[7:0], stage1_reg[15:8]} + 16'h00AA;
        end else begin
            stage2_comb = (stage1_reg << 1) - 16'h0055;
        end
    end

    // Level 3: Another combinational stage that mixes multiple signals
    always_comb begin
        stage3_comb = {stage2_comb[7:0], (stage2_comb & 16'h0F0F) ^ cycle_count};
    end

    // Level 4: Register the stage3 result when new data is ready. This forces sequential dependency back into combinational logic.
    always_ff @(posedge clk) begin
        if (reset) begin
            stage4_reg   <= 16'h0000;
            stage4_valid <= 1'b0;
            $display("Test");
        end else begin
            if (stage1_valid) begin
                stage4_reg   <= stage3_comb;
                stage4_valid <= 1'b1;
            end else begin
                stage4_valid <= 1'b0;
            end
        end
    end

    // Additional sequential block to simulate a second task that depends on stage4_reg
    logic [15:0] accumulator;
    always_ff @(posedge clk) begin
        if (reset) begin
            accumulator <= 16'h0000;
        end else if (stage4_valid) begin
            accumulator <= accumulator + stage4_reg;
        end
    end

    // Level 5: Final combinational handshake and output generation
    logic [11:0] status_bus;
    logic        busy_internal;
    always_comb begin
        stage5_comb = stage4_reg[3:0] + accumulator[3:0] + cycle_count;
        status_bus = (stage3_comb[11:0] ^ stage2_comb[11:0]) | stage4_reg[11:0];
        busy_internal = stage1_valid | stage4_valid;
        busy  = busy_internal;
        ready = stage4_valid & !busy_internal;
        result = {status_bus, stage5_comb};
    end

endmodule
