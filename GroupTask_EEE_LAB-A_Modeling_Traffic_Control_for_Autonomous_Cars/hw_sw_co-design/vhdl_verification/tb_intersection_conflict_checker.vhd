library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

entity tb_intersection_conflict_checker is
end entity;

architecture sim of tb_intersection_conflict_checker is
    constant CLK_PERIOD : time := 10 ns;

    signal clk                : std_logic := '0';
    signal reset_n            : std_logic := '0';
    signal request_valid      : std_logic := '0';
    signal request_zone_mask  : std_logic_vector(3 downto 0) := "0000";
    signal occupied_zone_mask : std_logic_vector(3 downto 0) := "0000";
    signal grant              : std_logic;
    signal conflict_detected  : std_logic;
    signal collision_flag     : std_logic;

    -- Exact masks derived from main.c CZ_MAP.
    -- Mask order is CZ4 CZ3 CZ2 CZ1.
    constant N_STRAIGHT : std_logic_vector(3 downto 0) := "0101"; -- CZ3,CZ1
    constant N_RIGHT    : std_logic_vector(3 downto 0) := "0100"; -- CZ3
    constant N_LEFT     : std_logic_vector(3 downto 0) := "0111"; -- CZ3,CZ1,CZ2
    constant S_STRAIGHT : std_logic_vector(3 downto 0) := "1010"; -- CZ2,CZ4
    constant S_RIGHT    : std_logic_vector(3 downto 0) := "0010"; -- CZ2
    constant S_LEFT     : std_logic_vector(3 downto 0) := "1110"; -- CZ2,CZ4,CZ3
    constant E_STRAIGHT : std_logic_vector(3 downto 0) := "1100"; -- CZ4,CZ3
    constant E_RIGHT    : std_logic_vector(3 downto 0) := "1101"; -- CZ4,CZ3,CZ1
    constant E_LEFT     : std_logic_vector(3 downto 0) := "1000"; -- CZ4
    constant W_STRAIGHT : std_logic_vector(3 downto 0) := "0011"; -- CZ1,CZ2
    constant W_RIGHT    : std_logic_vector(3 downto 0) := "1011"; -- CZ1,CZ2,CZ4
    constant W_LEFT     : std_logic_vector(3 downto 0) := "0001"; -- CZ1
begin
    clk <= not clk after CLK_PERIOD/2;

    dut: entity work.intersection_conflict_checker
        port map (
            clk                => clk,
            reset_n            => reset_n,
            request_valid      => request_valid,
            request_zone_mask  => request_zone_mask,
            occupied_zone_mask => occupied_zone_mask,
            grant              => grant,
            conflict_detected  => conflict_detected,
            collision_flag     => collision_flag
        );

    stimulus: process
        procedure apply_request(
            constant req_mask : in std_logic_vector(3 downto 0);
            constant occ_mask : in std_logic_vector(3 downto 0);
            constant expected_grant : in std_logic;
            constant label_text : in string
        ) is
        begin
            request_zone_mask  <= req_mask;
            occupied_zone_mask <= occ_mask;
            request_valid      <= '1';
            wait until rising_edge(clk);
            wait for 1 ns;

            assert grant = expected_grant
                report "Unexpected grant result for " & label_text
                severity error;

            assert collision_flag = '0'
                report "collision_flag became active for " & label_text
                severity failure;

            request_valid <= '0';
            wait until rising_edge(clk);
            wait for 1 ns;
        end procedure;
    begin
        reset_n <= '0';
        wait for 3*CLK_PERIOD;
        wait until rising_edge(clk);
        reset_n <= '1';
        wait until rising_edge(clk);

        -- 1. Empty intersection: North straight is granted.
        apply_request(N_STRAIGHT, "0000", '1', "North straight, empty intersection");

        -- 2. CZ3 occupied: North straight conflicts and is blocked.
        apply_request(N_STRAIGHT, "0100", '0', "North straight, CZ3 occupied");

        -- 3. CZ4 occupied: West straight uses CZ1/CZ2, so it is granted.
        apply_request(W_STRAIGHT, "1000", '1', "West straight, independent CZ4 occupied");

        -- 4. CZ2 occupied: West straight conflicts and is blocked.
        apply_request(W_STRAIGHT, "0010", '0', "West straight, CZ2 occupied");

        -- 5. East left uses CZ4 only; CZ1 occupied is not a conflict.
        apply_request(E_LEFT, "0001", '1', "East left, CZ1 occupied");

        -- 6. South left uses CZ2/CZ3/CZ4; CZ3 occupied causes rejection.
        apply_request(S_LEFT, "0100", '0', "South left, CZ3 occupied");

        -- 7. North left uses CZ1/CZ2/CZ3; only CZ4 occupied, therefore grant.
        apply_request(N_LEFT, "1000", '1', "North left, only CZ4 occupied");

        -- 8. North left conflicts when CZ1 is occupied.
        apply_request(N_LEFT, "0001", '0', "North left, CZ1 occupied");

        report "All testbench cases completed successfully." severity note;
        wait for 2*CLK_PERIOD;
        std.env.stop;
        wait;
    end process;
end architecture;
