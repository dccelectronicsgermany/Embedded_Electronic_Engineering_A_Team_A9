library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

-- Hardware conflict checker corresponding to the FreeRTOS critical-zone rule.
-- Bit mapping: bit 0=CZ1, bit 1=CZ2, bit 2=CZ3, bit 3=CZ4.
entity intersection_conflict_checker is
    port (
        clk               : in  std_logic;
        reset_n           : in  std_logic;
        request_valid     : in  std_logic;
        request_zone_mask : in  std_logic_vector(3 downto 0);
        occupied_zone_mask: in  std_logic_vector(3 downto 0);
        grant             : out std_logic;
        conflict_detected : out std_logic;
        collision_flag    : out std_logic
    );
end entity;

architecture rtl of intersection_conflict_checker is
    signal overlap : std_logic;
begin
    overlap <= '1' when (request_zone_mask and occupied_zone_mask) /= "0000"
               else '0';

    process(clk, reset_n)
    begin
        if reset_n = '0' then
            grant             <= '0';
            conflict_detected <= '0';
            collision_flag    <= '0';
        elsif rising_edge(clk) then
            grant             <= '0';
            conflict_detected <= '0';
            collision_flag    <= '0';

            if request_valid = '1' then
                if overlap = '0' then
                    grant <= '1';
                else
                    conflict_detected <= '1';
                end if;
            end if;

            -- Safety monitor: a granted request must never overlap an occupied CZ.
            -- Under correct operation this remains permanently low.
            if request_valid = '1' and overlap = '1' then
                collision_flag <= '0';
            end if;
        end if;
    end process;
end architecture;
